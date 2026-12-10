#pragma once

#include <algorithm>
#include <array>
#include <cfloat>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <vector>
#include <imgui.h>
#include "mythril/CTX.h"
#include "mythril/RenderGraphBuilder.h"

// one ring slot more than frames in flight, so the slot being rewritten belongs to a frame the CPU already waited on
struct GpuTimeline {
    static constexpr uint32_t kSlots = mythril::kNUM_FRAMES_IN_FLIGHT + 1;
    static constexpr uint32_t kMaxGroups = 64;
    struct Block {
        std::string name;
        mythril::PassDesc::Type type = mythril::PassDesc::Type::Graphics;
        mythril::QueueAffinity queue = mythril::QueueAffinity::Graphics;
        double startMs = 0.0;
        double endMs = 0.0;
        bool ran = true;
    };
    mythril::QueryPool pool;
    std::array<std::vector<Block>, kSlots> slotGroups;
    std::vector<Block> latest;
    std::vector<Block> averaged;
    uint64_t frame = 0;
    bool showAverage = true;
    static constexpr size_t kCpuHistory = 240;
    std::array<float, kCpuHistory> cpuFrameHistory{};
    double cpuFrameMs = 0.0;
    double cpuBuildMs = 0.0;
    double cpuExecuteMs = 0.0;
    bool hasCpu = false;

    uint32_t slot() const { return static_cast<uint32_t>(frame % kSlots); }

    // buildMs covers reset, build and compile, executeMs also holds the wait for a free frame and the swapchain image
    void recordCpu(const double frameMs, const double buildMs, const double executeMs) {
        constexpr double kAlpha = 0.05;
        const auto ema = [&](double& avg, const double v) {
            avg = hasCpu ? avg + (v - avg) * kAlpha : v;
        };
        ema(cpuFrameMs, frameMs);
        ema(cpuBuildMs, buildMs);
        ema(cpuExecuteMs, executeMs);
        cpuFrameHistory[frame % kCpuHistory] = static_cast<float>(frameMs);
        hasCpu = true;
    }
    uint32_t firstQuery() const { return slot() * 2 * kMaxGroups; }

    static std::vector<Block> GroupsOf(std::span<const mythril::ScheduledPass> schedule) {
        std::vector<Block> groups;
        for (const mythril::ScheduledPass& pass: schedule) {
            if (pass.culled) continue;
            if (pass.mergeGroup >= groups.size()) groups.resize(pass.mergeGroup + 1);
            Block& block = groups[pass.mergeGroup];
            if (!block.name.empty()) block.name += " + ";
            block.name += pass.name;
            block.type = pass.type;
            block.queue = pass.queue;
        }
        return groups;
    }

    // call between compile and execute, it reads the slot this frame is about to overwrite
    void collect(const mythril::CTX& ctx, std::span<const mythril::ScheduledPass> schedule) {
        if (!pool.valid()) return;
        const std::vector<Block>& groups = slotGroups[slot()];
        std::vector<Block> fresh;
        std::vector<std::array<uint64_t, 2>> ticks;
        std::vector<uint32_t> ready;
        uint64_t newest = 0;
        constexpr size_t kNoPass = SIZE_MAX;
        std::array<uint64_t, mythril::kQueueCount> queueEnd{};
        std::array<size_t, mythril::kQueueCount> previousReady{ kNoPass, kNoPass, kNoPass };
        std::vector<bool> endTrusted;
        for (uint32_t g = 0; g < groups.size(); ++g) {
            const auto q = static_cast<size_t>(groups[g].queue);
            std::array<uint64_t, 2> pair{};
            const bool read = ctx.getQueryPoolResults(pool.handle(), firstQuery() + 2 * g, pair) && pair[1] >= pair[0];
            // a pass execute did not stamp keeps an older frame's pair, which starts before the pass ahead of it on the queue
            if (!read || pair[0] < queueEnd[q]) {
                // execute defers the end stamp of the pass ahead past this one, so that end is late
                if (previousReady[q] != kNoPass) endTrusted[previousReady[q]] = false;
                previousReady[q] = kNoPass;
                continue;
            }
            queueEnd[q] = pair[1];
            previousReady[q] = ready.size();
            newest = std::max(newest, pair[1]);
            ready.push_back(g);
            ticks.push_back(pair);
            endTrusted.push_back(true);
        }
        // drop stamps from older frames, some drivers report an earlier frame's value as available
        uint64_t origin = UINT64_MAX;
        size_t kept = 0;
        for (size_t i = 0; i < ready.size(); ++i) {
            if (!endTrusted[i] || ctx.timestampTicksToNs(newest - ticks[i][0]) > 1e9) continue;
            origin = std::min(origin, ticks[i][0]);
            fresh.push_back(groups[ready[i]]);
            ticks[kept++] = ticks[i];
        }
        ticks.resize(kept);
        for (size_t i = 0; i < fresh.size(); ++i) {
            fresh[i].startMs = ctx.timestampTicksToNs(ticks[i][0] - origin) * 1e-6;
            fresh[i].endMs = ctx.timestampTicksToNs(ticks[i][1] - origin) * 1e-6;
        }
        if (fresh.empty()) {
            slotGroups[slot()] = GroupsOf(schedule);
            return;
        }
        // passes are kept by name once seen, so a pass a frame skips keeps its row and its last times
        for (Block& b: latest) b.ran = false;
        for (Block& b: averaged) b.ran = false;
        for (Block& b: fresh) {
            const auto it = std::ranges::find(averaged, b.name, &Block::name);
            if (it == averaged.end()) {
                averaged.push_back(b);
                latest.push_back(std::move(b));
                continue;
            }
            constexpr double kAlpha = 0.02;
            it->startMs += (b.startMs - it->startMs) * kAlpha;
            it->endMs += (b.endMs - it->endMs) * kAlpha;
            latest[it - averaged.begin()] = std::move(b);
        }
        // a pass that ran without stamps (MoltenVK split multiview) stays visible with its last times
        for (const Block& g: groups) {
            const auto it = std::ranges::find(averaged, g.name, &Block::name);
            if (it == averaged.end()) continue;
            it->ran = true;
            latest[it - averaged.begin()].ran = true;
        }
        slotGroups[slot()] = GroupsOf(schedule);
    }
    void advance() { ++frame; }
};

// Metal capture rejects the Metal 4 counter heaps that back timestamp pools on KosmicKrisp
inline mythril::QueryPool CreateGpuTimelinePool(mythril::CTX& ctx) {
    if (std::getenv("MTL_CAPTURE_ENABLED")) return {};
    return ctx.createQueryPool({
        .count = GpuTimeline::kSlots * 2 * GpuTimeline::kMaxGroups,
        .debugName = "GPU Timeline Queries",
    });
}

inline void DrawGpuTimeline(GpuTimeline& timeline) {
    ImGui::SetNextWindowSize({ 1400, 560 }, ImGuiCond_FirstUseEver);
    const std::vector<GpuTimeline::Block>& blocks = timeline.showAverage ? timeline.averaged : timeline.latest;
    if (!ImGui::Begin("GPU Timeline") || blocks.empty()) {
        ImGui::End();
        return;
    }
    double frameMs = 0.0, busyMs = 0.0;
    std::array<bool, mythril::kQueueCount> usedQueue{};
    for (const GpuTimeline::Block& b: blocks) {
        if (!b.ran) continue;
        frameMs = std::max(frameMs, b.endMs);
        busyMs += b.endMs - b.startMs;
        usedQueue[static_cast<size_t>(b.queue)] = true;
    }
    if (timeline.hasCpu) {
        ImGui::Text("CPU frame %.3f ms (%.0f fps), graph build + compile %.3f ms, execute %.3f ms (includes frame wait)", timeline.cpuFrameMs, 1000.0 / std::max(timeline.cpuFrameMs, 1e-6), timeline.cpuBuildMs, timeline.cpuExecuteMs);
        const float peak = *std::ranges::max_element(timeline.cpuFrameHistory);
        // offset starts the plot at the oldest sample so new frames enter on the right
        ImGui::PlotLines("##cpuframe", timeline.cpuFrameHistory.data(), static_cast<int>(GpuTimeline::kCpuHistory), static_cast<int>(timeline.frame % GpuTimeline::kCpuHistory), nullptr, 0.f, std::max(peak, 1.f), { -FLT_MIN, ImGui::GetTextLineHeight() * 3.f });
    }
    ImGui::Text("GPU frame %.3f ms, sum of passes %.3f ms", frameMs, busyMs);
    ImGui::SameLine(0.f, ImGui::GetStyle().ItemSpacing.x * 4.f);
    ImGui::Checkbox("Average (EMA)", &timeline.showAverage);

    // indexed by PassDesc::Type
    constexpr const char* kTypeNames[] = { "Graphics", "Compute", "Transfer", "Ray Tracing" };
    constexpr ImU32 kFill[] = { IM_COL32(147, 196, 125, 255), IM_COL32(255, 217, 102, 255), IM_COL32(183, 183, 183, 255), IM_COL32(224, 102, 102, 255) };

    constexpr const char* kQueueNames[] = { "main", "async compute", "async transfer" };
    const float lineH = ImGui::GetTextLineHeight();
    const float blockH = 3.f * lineH;
    constexpr int kLabelLines = 4;
    const float rowH = 2.f * kLabelLines * lineH + blockH + ImGui::GetStyle().ItemSpacing.y * 2.f;
    float gutter = 0.f;
    for (size_t q = 0; q < mythril::kQueueCount; ++q)
        if (usedQueue[q]) gutter = std::max(gutter, ImGui::CalcTextSize(kQueueNames[q]).x);
    gutter += ImGui::GetStyle().ItemSpacing.x;
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImU32 text = ImGui::GetColorU32(ImGuiCol_Text);
    const ImU32 border = ImGui::GetColorU32(ImGuiCol_Border, 4.f);

    std::vector<std::pair<ImVec2, ImVec2>> rects(blocks.size());
    int hovered = -1;
    for (size_t q = 0; q < mythril::kQueueCount; ++q) {
        if (!usedQueue[q]) continue;
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const float width = std::max(ImGui::GetContentRegionAvail().x - gutter, 1.f);
        const float scale = width / static_cast<float>(std::max(frameMs, 1e-6));
        const float x0 = origin.x + gutter;
        const float top = origin.y + kLabelLines * lineH;
        const float bottom = top + blockH;
        draw->AddText({ origin.x, top + (blockH - lineH) * 0.5f }, text, kQueueNames[q]);

        std::vector<size_t> order;
        for (size_t i = 0; i < blocks.size(); ++i) {
            const GpuTimeline::Block& b = blocks[i];
            if (!b.ran || static_cast<size_t>(b.queue) != q) continue;
            const ImVec2 pMin{ x0 + static_cast<float>(b.startMs) * scale, top };
            const ImVec2 pMax{ std::max(x0 + static_cast<float>(b.endMs) * scale, pMin.x + 1.f), bottom };
            rects[i] = { pMin, pMax };
            draw->AddRectFilled(pMin, pMax, kFill[static_cast<size_t>(b.type)]);
            draw->AddRect(pMin, pMax, border);
            if (ImGui::IsMouseHoveringRect(pMin, pMax)) {
                hovered = static_cast<int>(i);
                ImGui::SetTooltip("%s\n%s on %s\nstart %.3f ms\nduration %.3f ms", b.name.c_str(), kTypeNames[static_cast<size_t>(b.type)], kQueueNames[q], b.startMs, b.endMs - b.startMs);
            }
            order.push_back(i);
        }

        // longest passes label first so they win the free lines, a label that finds no free line is skipped (the tooltip and the table still name it)
        std::ranges::sort(order, std::greater{}, [&](const size_t i) {
            return blocks[i].endMs - blocks[i].startMs;
        });
        std::array<float, kLabelLines> nameRight{};
        std::array<float, kLabelLines> timeRight{};
        nameRight.fill(-FLT_MAX);
        timeRight.fill(-FLT_MAX);
        const auto place = [&](std::array<float, kLabelLines>& right, const float center, const float textW) -> std::optional<std::pair<float, int>> {
            const float left = std::max(std::min(center - textW * 0.5f, x0 + width - textW), x0);
            const auto free = std::ranges::find_if(right, [&](const float r) {
                return left >= r;
            });
            if (free == right.end()) return std::nullopt;
            *free = left + textW + ImGui::GetStyle().ItemSpacing.x;
            return std::pair{ left, static_cast<int>(free - right.begin()) };
        };
        for (const size_t i: order) {
            const GpuTimeline::Block& b = blocks[i];
            const auto& [pMin, pMax] = rects[i];
            const float center = (pMin.x + pMax.x) * 0.5f;

            char timeBuf[32];
            std::snprintf(timeBuf, sizeof(timeBuf), "%.3f ms", b.endMs - b.startMs);
            const float nameW = ImGui::CalcTextSize(b.name.c_str()).x;
            const float timeW = ImGui::CalcTextSize(timeBuf).x;
            // name and time are one label, both lines are placed or neither
            const auto nameSave = nameRight;
            const auto timeSave = timeRight;
            const auto namePos = place(nameRight, center, nameW);
            const auto timePos = namePos ? place(timeRight, center, timeW) : std::nullopt;
            if (!timePos) {
                nameRight = nameSave;
                timeRight = timeSave;
                continue;
            }
            draw->AddText({ namePos->first, top - (1.f + static_cast<float>(namePos->second)) * lineH }, text, b.name.c_str());
            draw->AddText({ timePos->first, bottom + static_cast<float>(timePos->second) * lineH }, text, timeBuf);
        }
        ImGui::Dummy({ width + gutter, rowH });
    }

    std::vector<size_t> ranked(blocks.size());
    std::iota(ranked.begin(), ranked.end(), size_t{ 0 });
    // rank by the average even when showing the latest frame, so rows do not swap places every frame
    std::ranges::sort(ranked, std::greater{}, [&](const size_t i) {
        return timeline.averaged[i].endMs - timeline.averaged[i].startMs;
    });
    double longestMs = 0.0;
    for (const GpuTimeline::Block& b: blocks) longestMs = std::max(longestMs, b.endMs - b.startMs);
    const ImU32 skippedText = IM_COL32(230, 90, 90, 255);

    int tableHovered = -1;
    if (ImGui::BeginTable("##passes", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp, { 0.f, 0.f })) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Pass", ImGuiTableColumnFlags_WidthStretch, 3.f);
        ImGui::TableSetupColumn("Queue", ImGuiTableColumnFlags_WidthStretch, 1.5f);
        ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthStretch, 1.f);
        ImGui::TableSetupColumn("ms", ImGuiTableColumnFlags_WidthStretch, 1.f);
        ImGui::TableSetupColumn("##bar", ImGuiTableColumnFlags_WidthStretch, 4.f);
        ImGui::TableHeadersRow();
        for (const size_t i: ranked) {
            const GpuTimeline::Block& b = blocks[i];
            const double ms = b.endMs - b.startMs;
            ImGui::TableNextRow();
            if (static_cast<int>(i) == hovered)
                ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, ImGui::GetColorU32(ImGuiCol_HeaderHovered));
            // a skipped pass stays in red with the time from the last frame it ran
            if (!b.ran) ImGui::PushStyleColor(ImGuiCol_Text, skippedText);
            ImGui::TableSetColumnIndex(0);
            ImGui::PushID(static_cast<int>(i));
            ImGui::Selectable(b.name.c_str(), false, ImGuiSelectableFlags_SpanAllColumns);
            ImGui::PopID();
            if (ImGui::IsItemHovered()) tableHovered = static_cast<int>(i);
            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(kQueueNames[static_cast<size_t>(b.queue)]);
            ImGui::TableSetColumnIndex(2);
            ImGui::TextUnformatted(kTypeNames[static_cast<size_t>(b.type)]);
            ImGui::TableSetColumnIndex(3);
            ImGui::Text("%.3f", ms);
            if (!b.ran) ImGui::PopStyleColor();
            ImGui::TableSetColumnIndex(4);
            ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ImGui::ColorConvertU32ToFloat4(kFill[static_cast<size_t>(b.type)]));
            ImGui::ProgressBar(static_cast<float>(ms / std::max(longestMs, 1e-9)), { -FLT_MIN, lineH * 0.6f }, "");
            ImGui::PopStyleColor();
        }
        ImGui::EndTable();
    }

    // outline the block of the hovered table row, the draw list keeps it above the blocks drawn earlier
    if (tableHovered >= 0 && blocks[tableHovered].ran) {
        const auto& [pMin, pMax] = rects[tableHovered];
        draw->AddRect({ pMin.x - 1.f, pMin.y - 1.f }, { pMax.x + 1.f, pMax.y + 1.f }, IM_COL32(255, 255, 255, 255), 0.f, 0, 2.f);
    }
    ImGui::End();
}
