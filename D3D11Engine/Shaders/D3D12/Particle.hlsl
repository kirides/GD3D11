cbuffer FrameCB    : register(b0) { float4x4 ViewProj; };
cbuffer ParticleCB : register(b1) { float3 CameraPosition; float DarkWorld; };   // DarkWorld: 1 = indoor world in its compiled light
// Heap CBV of TransparencyFrameData (0xFFFFFFFF = unavailable) + the bucket's TF_MODE_*.
// Pushed per draw (include/RootLayout_Passes.hlsli): ParticlePSCB here, ParticlePullCB below.
#define PARTICLE_FIELDS_PS( F, S ) F( S, uint, TransparencyFrameIndex ) F( S, uint, FogMode )
#define PARTICLE_FIELDS_PULL( F, S ) F( S, uint, ParticleInstanceBase )
#include "include/RootLayout_Passes.hlsli"
GD_SLOT_CBUFFER( PARTICLE, PS, ParticlePSCB )
#include "include/TransparencyFog.hlsl"
#include "../include/ParticleWeather.hlsl"   // shared with D3D11 PS_ParticleBlend

Texture2D    tx  : register(t0);
SamplerState smp : register(s0);
SamplerComparisonState rainCmp : register(s1);   // the rain/sky occlusion map (ParticleSkyExposure)

float3 SrgbToLinear( float3 c )   // accurate sRGB EOTF — linearize gamma-encoded albedo so lighting is done in linear space
{
    return select( c <= 0.04045, c / 12.92, pow( ( c + 0.055 ) / 1.055, 2.4 ) );
}

struct VS_IN {
    uint   vertexID : SV_VertexID;
    float3 pos      : POSITION;
    float4 dif      : DIFFUSE;
    float3 size     : SIZE;
    uint   type     : TYPE;
    float3 vel      : VELOCITY;
};
struct VS_OUT {
    float4 clip : SV_POSITION;
    float2 uv   : TEXCOORD0;
    float4 dif  : TEXCOORD1;
    float3 wpos : TEXCOORD2;
    nointerpolation float4 center : TEXCOORD3;   // the particle's own position, for its sky exposure; w = DarkWorld
};

// Vertex pulling: ParticleInstanceInfo (56 B: pos f3 @0, color f4 @12, size f3 @28, type u32 @40, velocity f3 @44) from the frame's
// instance ring (root SRV at offset 0); each draw's first element comes in b3, since SV_InstanceID excludes StartInstanceLocation.
ByteAddressBuffer ParticleInstances : register(t1);
GD_SLOT_CBUFFER( PARTICLE, PULL, ParticlePullCB )
struct VS_ENTRY_IN { uint vid : SV_VertexID; uint iid : SV_InstanceID; };
VS_IN FetchParticle( VS_ENTRY_IN e )
{
    const uint a = ( ParticleInstanceBase + e.iid ) * 56;
    VS_IN i;
    i.vertexID = e.vid;
    i.pos  = asfloat( ParticleInstances.Load3( a ) );
    i.dif  = asfloat( ParticleInstances.Load4( a + 12 ) );
    i.size = asfloat( ParticleInstances.Load3( a + 28 ) );
    i.type = ParticleInstances.Load( a + 40 );
    i.vel  = asfloat( ParticleInstances.Load3( a + 44 ) );
    return i;
}

static const float tu[4] = { 0.0, 1.0, 0.0, 1.0 };
static const float tv[4] = { 1.0, 1.0, 0.0, 0.0 };
static const float vr[4] = { -1.0,  1.0, -1.0, 1.0 };
static const float vu[4] = { -1.0, -1.0,  1.0, 1.0 };

// Billboard axes must never come out of normalize( 0 ): that is NaN, and a NaN corner drops (or smears) the whole
// quad. It happens for VELO/VELO3D particles that don't move (the Light spell's MFX_LIGHT_* rays, velavg 0.001),
// for velocity along the view ray, and for the default orientation seen straight from above or below.
float3 ParticleSafeNormalize( float3 v, float3 fallback )
{
    const float lenSq = dot( v, v );
    return lenSq > 1.0e-16 ? v * rsqrt( lenSq ) : fallback;
}

// Unit vector perpendicular to n, cross( n, preferred ) when that exists.
float3 ParticlePerpendicular( float3 n, float3 preferred )
{
    const float3 c = cross( n, preferred );
    if ( dot( c, c ) > 1.0e-12 )
        return normalize( c );
    const float3 alt = cross( n, abs( n.x ) < 0.9 ? float3( 1.0, 0.0, 0.0 ) : float3( 0.0, 0.0, 1.0 ) );
    return normalize( alt );
}

VS_OUT VSMain( VS_ENTRY_IN e )
{
    const VS_IN i = FetchParticle( e );
    float3 planeNormal = ParticleSafeNormalize( CameraPosition - i.pos, float3( 0.0, 0.0, 1.0 ) );
    float3 position = i.pos;
    float3 upVector;
    float3 rightVector;

    int visIsQuadPoly = int( step( 10.0, float( i.type ) ) );
    int visOrientation = int( i.type ) - ( 10 * visIsQuadPoly );
    float sizeScale = mad( 0.5, float( visIsQuadPoly ), 0.5 );

    if ( visOrientation == 2 ) {
        rightVector = i.size;
        upVector = i.vel;
    } else if ( visOrientation == 3 ) {
        float3 velY = ParticleSafeNormalize( i.vel, float3( 0.0, 1.0, 0.0 ) );
        float3 velX = ParticlePerpendicular( planeNormal, velY );
        rightVector = velX * i.size.x * sizeScale;
        upVector = velY * i.size.y * sizeScale;
    } else if ( visOrientation == 1 ) {
        float3 velY = ParticleSafeNormalize( i.vel, float3( 0.0, 1.0, 0.0 ) );
        float3 velX = ParticlePerpendicular( planeNormal, velY );
        velY = normalize( cross( planeNormal, velX ) );   // velX is unit and perpendicular to planeNormal
        rightVector = velX * i.size.x * sizeScale;
        upVector = velY * i.size.y * sizeScale;
    } else {
        upVector = float3( 0.0, 1.0, 0.0 );
        rightVector = ParticlePerpendicular( planeNormal, upVector );
        upVector = normalize( cross( planeNormal, rightVector ) );
        rightVector = rightVector * i.size.x * sizeScale;
        upVector = upVector * i.size.y * sizeScale;
        position += float3( i.size.x * 0.5, -i.size.y * 0.5, 0.0 ) * float( 1 - visIsQuadPoly );
    }

    position += rightVector * vr[i.vertexID];
    position += upVector * vu[i.vertexID];

    VS_OUT o;
    o.clip = mul( float4( position, 1.0 ), ViewProj );
    o.wpos = position;
    o.center = float4( i.pos, DarkWorld );
    o.uv   = float2( tu[i.vertexID], tv[i.vertexID] );
    o.dif  = float4( i.dif.rgb, pow( i.dif.a, 2.2 ) );   // gamma the alpha, like VS_ParticlePoint
    return o;
}

float4 PSMain( VS_OUT i ) : SV_TARGET
{
    float4 c = tx.Sample( smp, i.uv );
    // A dark world's fog must stay as faint as over stored colors (BlendAlphaOverDark); i.dif.a is gamma'd already
    if ( FogMode == TF_MODE_BLEND && i.center.w > 0.5 ) c.a = pow( c.a, 2.2 );
    c *= i.dif;   // color = texture * particle diffuse (blend picks add/alpha/mul)
    // Both scale by the alpha, and black adds nothing: skip the weather, the backdrop and the fog
    [branch] if ( ( FogMode == TF_MODE_BLEND && c.a <= 0.0 ) || ( FogMode == TF_MODE_ADD && ( c.a <= 0.0 || all( c.rgb <= 0.0 ) ) ) )
        return float4( 0.0, 0.0, 0.0, c.a );
    float3 s = saturate( c.rgb );
    float3 lin = SrgbToLinear( s );   // linearize rgb for the linear HDR buffer (emissive)
    [branch] if ( FogMode == TF_MODE_BLEND && TransparencyFrameIndex != 0xFFFFFFFFu )
    {
        const TransparencyWeather tw = LoadTransparencyWeather( TransparencyFrameIndex );
        ParticleWeatherState w;
        w.rainFx = tw.RainFx;
        w.overcast = tw.Overcast;
        w.sunHeight = tw.SunHeight;
        w.tint = tw.WeatherTint;
        w.active = tw.WeatherActive;
        [branch] if ( ParticleWeatherWanted( w ) )
        {
            float exposure = 1.0;
            [branch] if ( tw.RainMapIndex != 0xFFFFFFFFu )
            {
                Texture2D rainMap = GD_HEAP( tw.RainMapIndex );
                exposure = ParticleSkyExposure( rainMap, rainCmp, tw.RainViewProj, i.center.xyz );
            }
            lin = ApplyParticleWeather( w, lin, c.a, exposure );
        }
    }
    return float4( FinishTransparentColor( TransparencyFrameIndex, FogMode, i.clip.xy, i.wpos,
        s, lin, c.a ), c.a );
}
