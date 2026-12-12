Texture2D Source : register(t0);
SamplerState Linear : register(s0);

float4 PS(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    uint w, h;
    Source.GetDimensions(w, h);
    // 四次双线性采样组成可分离的 [1,3,3,1]/8 滤波，相邻输出像素共享输入。
    float2 step = 0.75 / float2(w, h);
    float2 crossStep = float2(step.x, -step.y);
    return 0.25 * (Source.SampleLevel(Linear, uv - step, 0) + Source.SampleLevel(Linear, uv + step, 0) + Source.SampleLevel(Linear, uv - crossStep, 0) +
                   Source.SampleLevel(Linear, uv + crossStep, 0));
}
