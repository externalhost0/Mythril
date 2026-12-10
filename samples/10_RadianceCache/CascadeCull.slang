import Shared;

struct DrawCommand {
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int vertexOffset;
    uint firstInstance;
};

struct CascadeCullPushConstant {
    Ptr<Cascades> cascades;
    Ptr<DrawBounds> bounds;
    Ptr<DrawCommand> commands;
    // kCascadeCount lists of drawCount commands, one per cascade
    Ptr<DrawCommand> culled;
    uint drawCount;
    uint cascadeMask;
};

[[vk::push_constant]]
CascadeCullPushConstant push;

// the ortho fit already reaches toward the sun, so a box inside the clip volume is a caster for that cascade
bool overlapsCascade(DrawBounds b, float4x4 viewProj) {
    const float3 center = mul(viewProj, float4(b.center, 1)).xyz;
    const float3x3 linear = float3x3(viewProj[0].xyz, viewProj[1].xyz, viewProj[2].xyz);
    const float3 extent = mul(abs(linear), b.extent);
    return all(center + extent >= float3(-1, -1, 0)) && all(center - extent <= float3(1, 1, 1));
}

[shader("compute")]
[numthreads(64, 1, 1)]
void cs_main(uint3 id: SV_DispatchThreadID) {
    if (id.x >= push.drawCount) return;
    DrawCommand command = push.commands[id.x];
    const DrawBounds b = push.bounds[command.firstInstance];
    for (uint i = 0; i < kCascadeCount; i++) {
        if ((push.cascadeMask & (1u << i)) == 0) continue;
        command.instanceCount = overlapsCascade(b, push.cascades[0].viewProj[i]) ? 1 : 0;
        push.culled[i * push.drawCount + id.x] = command;
    }
}
