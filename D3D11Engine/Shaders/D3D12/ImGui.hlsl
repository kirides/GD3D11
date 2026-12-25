// ImGui draw data through the RHI (ImGuiRhi.cpp); same math as imgui_impl_dx12's built-in shaders.
cbuffer ImGuiConstants : register( b0 )
{
    float2 G_Scale;   // display units to NDC
    float2 G_Offset;
};
Texture2D    G_Texture : register( t0 );
SamplerState G_Sampler : register( s0 );

struct VS_IN  { float2 pos : POSITION; float2 uv : TEXCOORD0; float4 col : COLOR0; };
struct VS_OUT { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; float4 col : COLOR0; };

VS_OUT VSMain( VS_IN i )
{
    VS_OUT o;
    o.pos = float4( i.pos * G_Scale + G_Offset, 0.5, 1.0 );
    o.uv = i.uv;
    o.col = i.col;
    return o;
}

float4 PSMain( VS_OUT i ) : SV_TARGET
{
    return i.col * G_Texture.Sample( G_Sampler, i.uv );
}
