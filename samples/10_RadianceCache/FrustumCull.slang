import Shared;

struct DrawCommand {
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int vertexOffset;
    uint firstInstance;
};

struct FrustumCullPushConstant {
    float4x4 viewProj;
    Ptr<Cascades> cascades;
    Ptr<DrawBounds> bounds;
    Ptr<DrawCommand> commands;
    // the scene's drawCount commands, then drawCount more for each cascade
    Ptr<DrawCommand> culled;
    uint drawCount;
    uint opaqueCount;
    uint cascadeMask;
    uint pad;
};

[[vk::push_constant]]
FrustumCullPushConstant push;

// for the cascades the ortho fit already reaches toward the sun, so a box inside the volume is a caster
bool overlapsFrustum(DrawBounds b, float4x4 m) {
    const float4 planes[6] = { m[3] + m[0], m[3] - m[0], m[3] + m[1], m[3] - m[1], m[2], m[3] - m[2] };
    for (uint i = 0; i < 6; i++) {
        if (dot(planes[i].xyz, b.center) + dot(abs(planes[i].xyz), b.extent) + planes[i].w < 0) return false;
    }
    return true;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void cs_main(uint3 id: SV_DispatchThreadID) {
    if (id.x >= push.drawCount) return;
    DrawCommand command = push.commands[id.x];
    const DrawBounds b = push.bounds[command.firstInstance];
    command.instanceCount = overlapsFrustum(b, push.viewProj) ? 1 : 0;
    push.culled[id.x] = command;
    if (id.x >= push.opaqueCount) return;
    for (uint i = 0; i < kCascadeCount; i++) {
        if ((push.cascadeMask & (1u << i)) == 0) continue;
        command.instanceCount = overlapsFrustum(b, push.cascades[0].viewProj[i]) ? 1 : 0;
        push.culled[(i + 1) * push.drawCount + id.x] = command;
    }
}
