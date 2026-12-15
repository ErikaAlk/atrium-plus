// 比较当前背景与已显示的背景。显示器捕获使用 UNORM，忽略透明度通道。

Texture2D<float4> Cur : register(t0);
Texture2D<float4> Prev : register(t1);
RWStructuredBuffer<uint> Out : register(u0);

cbuffer CompareParams : register(b0)
{
    uint Width;
    uint Height;
    uint TilesX;
    uint TileSize;
};

// 任务栏和面板只需要知道颜色是否改变。每组最多写一次全局结果。
groupshared uint GroupChanged;

[numthreads(16, 16, 1)] void CSChanged(uint3 id : SV_DispatchThreadID, uint index : SV_GroupIndex) {
    if (index == 0)
        GroupChanged = 0;
    GroupMemoryBarrierWithGroupSync();
    if (id.x < Width && id.y < Height) {
        if (any(Cur.Load(int3(id.xy, 0)).rgb != Prev.Load(int3(id.xy, 0)).rgb))
            InterlockedOr(GroupChanged, 1);
    }
    GroupMemoryBarrierWithGroupSync();
    if (index == 0 && GroupChanged != 0)
        InterlockedOr(Out[0], 1);
}

// 诊断热力图需要变化像素数、最大色差和各区域的最大色差。
groupshared uint GroupCount;
groupshared uint GroupMax;

[numthreads(16, 16, 1)] void CS(uint3 id : SV_DispatchThreadID, uint3 local : SV_GroupThreadID, uint3 group : SV_GroupID) {
    if (local.x == 0 && local.y == 0) {
        GroupCount = 0;
        GroupMax = 0;
    }
    GroupMemoryBarrierWithGroupSync();

    uint m = 0;
    if (id.x < Width && id.y < Height) {
        float3 d = abs(Cur.Load(int3(id.xy, 0)).rgb - Prev.Load(int3(id.xy, 0)).rgb);
        m = (uint)round(max(d.r, max(d.g, d.b)) * 255.0);
    }
    if (m != 0) {
        InterlockedAdd(GroupCount, 1);
        InterlockedMax(GroupMax, m);
        // 处理同一组横跨多个区域的情况。
        if (TileSize != 16 && TileSize < max(Width, Height))
            InterlockedMax(Out[2 + (id.y / TileSize) * TilesX + id.x / TileSize], m);
    }
    GroupMemoryBarrierWithGroupSync();
    if (local.x == 0 && local.y == 0 && GroupCount != 0) {
        InterlockedAdd(Out[0], GroupCount);
        InterlockedMax(Out[1], GroupMax);
        if (TileSize == 16 || TileSize >= max(Width, Height))
            InterlockedMax(Out[2 + (group.y * 16 / TileSize) * TilesX + group.x * 16 / TileSize], GroupMax);
    }
}
