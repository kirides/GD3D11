// D3D12 fog zones (include/FogZones.hlsl): CSGenerate marches the half-resolution layer, PSComposite blends it onto
// the linear HDR scene after the height fog.

#include "include/AtmosphericScattering.hlsl"   // the Atmosphere cbuffer (b1)

// Generate: Idx0 = scene depth SRV, Idx1 = layer UAV, Idx2 = footprint depth UAV
// Composite: Idx0 = layer SRV, Idx1 = footprint depth SRV, Idx2 = scene depth SRV, Idx3 = 1 when the layer was marched
// (GD_MSAA: | multisampled scene depth SRV << 1)
cbuffer FogZonePassCB : register( b0 ) { uint Idx0; uint Idx1; uint Idx2; uint Idx3; };

float3 FogZoneScatterGround( float3 worldPos, float3 color ) { return ApplyAtmosphericScatteringGround( GetAtmosphere(), worldPos, color, true ); }

float4 FogZoneLoadLayer( int2 p ) { Texture2D t = GD_HEAP( Idx0 ); return t.Load( int3( p, 0 ) ); }
float FogZoneLoadDepth( int2 p ) { Texture2D<float> t = GD_HEAP( Idx1 ); return t.Load( int3( p, 0 ) ); }
int2 FogZoneLayerSize()
{
    Texture2D t = GD_HEAP( Idx0 );
    uint w, h;
    t.GetDimensions( w, h );
    return max( int2( w, h ), int2( 1, 1 ) );
}

#define FOG_ZONE_CB_REGISTER b2
#define FOG_ZONE_BINDLESS_NOISE
#define FOG_ZONES_COMPOSITE
#define FOG_ZONE_GATHER
float4 FogZoneGatherAlpha( float2 uv );
#include "../include/FogZones.hlsl"
float4 FogZoneGatherAlpha( float2 uv ) { Texture2D t = GD_HEAP( Idx0 ); return t.GatherAlpha( FZ_NoiseSampler, uv ); }

[numthreads( 8, 8, 1 )]
void CSGenerate( uint3 id : SV_DispatchThreadID )
{
    RWTexture2D<float4> layerOut = GD_HEAP( Idx1 );
    RWTexture2D<float>  depthOut = GD_HEAP( Idx2 );
    uint width, height;
    layerOut.GetDimensions( width, height );
    if ( id.x >= width || id.y >= height ) return;

    Texture2D<float> depthTex = GD_HEAP( Idx0 );
    uint depthWidth, depthHeight;
    depthTex.GetDimensions( depthWidth, depthHeight );
    float2 uv = ( float2( id.xy ) + 0.5f ) / float2( width, height );
    int2 maxPixel = int2( depthWidth, depthHeight ) - 1;
    int2 base = int2( floor( uv * float2( depthWidth, depthHeight ) + 0.5f ) ) - 1;
    float4 footprint = float4(
        depthTex.Load( int3( clamp( base, 0, maxPixel ), 0 ) ),
        depthTex.Load( int3( clamp( base + int2( 1, 0 ), 0, maxPixel ), 0 ) ),
        depthTex.Load( int3( clamp( base + int2( 0, 1 ), 0, maxPixel ), 0 ) ),
        depthTex.Load( int3( clamp( base + int2( 1, 1 ), 0, maxPixel ), 0 ) ) );

    float closest;
    layerOut[id.xy] = GenerateFogZoneTexel( uv, footprint, float2( id.xy ) + 0.5f, closest );
    depthOut[id.xy] = closest;
}

struct VS_OUT { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

VS_OUT VSFullscreen( uint vid : SV_VertexID )
{
    VS_OUT o;
    o.uv = float2( ( vid << 1 ) & 2, vid & 2 );
    o.pos = float4( o.uv * float2( 2, -2 ) + float2( -1, 1 ), 0, 1 );
    return o;
}

#ifdef GD_MSAA
#include "include/MsaaEdge.hlsl"
#endif

// The mist, and inside a _SUB zone the dimmed view
float4 PSComposite( VS_OUT i ) : SV_TARGET
{
    Texture2D<float> sceneDepth = GD_HEAP( Idx2 );
    float targetDepth = sceneDepth.Load( int3( int2( i.pos.xy ), 0 ) );
    float4 fog = 0.0f;
#ifdef GD_MSAA
    // A pixel over several surfaces takes the mean of its samples' mist
    float d[GD_MSAA];
    [branch] if ( MsaaEdgeDepths( Idx3 >> 1, int2( i.pos.xy ), targetDepth, d ) )
    {
        float4 sum = 0.0;
        [loop] for ( uint s = 0; s < GD_MSAA; ++s )
        {
            float4 f = 0.0;
            [branch] if ( Idx3 & 1u ) f = CompositeFogZones( i.uv, d[s], i.pos.xy );
            sum += ApplyFogZoneSubView( f, i.uv, d[s] );
        }
        return sum / GD_MSAA;
    }
    [branch] if ( Idx3 & 1u ) fog = CompositeFogZones( i.uv, targetDepth, i.pos.xy );
#else
    [branch] if ( Idx3 != 0u ) fog = CompositeFogZones( i.uv, targetDepth, i.pos.xy );
#endif
    return ApplyFogZoneSubView( fog, i.uv, targetDepth );
}
