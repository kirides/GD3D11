cbuffer FrameCB    : register(b0) { float4x4 ViewProj; };
cbuffer ParticleCB : register(b1) { float3 CameraPosition; float _ppad; };
// Heap CBV of TransparencyFrameData (0xFFFFFFFF = unavailable) + the bucket's TF_MODE_*.
// Pushed per draw (include/RootLayout_Passes.hlsli): ParticlePSCB here, ParticlePullCB (VERTEX_PULL) below.
#define PARTICLE_FIELDS_PS( F, S ) F( S, uint, TransparencyFrameIndex ) F( S, uint, FogMode )
#define PARTICLE_FIELDS_PULL( F, S ) F( S, uint, ParticleInstanceBase )
#include "include/RootLayout_Passes.hlsli"
GD_SLOT_CBUFFER( PARTICLE, PS, ParticlePSCB )
#include "include/TransparencyFog.hlsl"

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
    nointerpolation float3 center : TEXCOORD3;   // the particle's own position, for its sky exposure
};

// VERTEX_PULL: ParticleInstanceInfo (56 B: pos f3 @0, color f4 @12, size f3 @28, type u32 @40, velocity f3 @44) from the frame's
// instance ring (root SRV at offset 0); each draw's first element comes in b3, since SV_InstanceID excludes StartInstanceLocation.
#ifdef VERTEX_PULL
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
#else
typedef VS_IN VS_ENTRY_IN;
VS_IN FetchParticle( VS_ENTRY_IN e ) { return e; }
#endif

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
    o.center = i.pos;
    o.uv   = float2( tu[i.vertexID], tv[i.vertexID] );
    o.dif  = float4( i.dif.rgb, pow( i.dif.a, 2.2 ) );   // gamma the alpha, like VS_ParticlePoint
    return o;
}

// How much open sky a particle sees: 1 outdoors, 0 under a roof or in a cave. Read once at the particle's centre
// (5-tap PCF, about 1 m wide), so a puff straddling a door frame changes as a whole instead of being cut along
// the roof line. Outside the map: open sky, as Wetness.hlsl.
float ParticleSkyExposure( TransparencyWeather w, float3 center )
{
    [branch] if ( w.RainMapIndex == 0xFFFFFFFFu ) return 1.0;
    Texture2D rainMap = GD_HEAP( w.RainMapIndex );
    float4 clip = mul( float4( center, 1.0 ), w.RainViewProj );
    clip.xyz /= clip.w;
    const float2 uv = clip.xy * float2( 0.5, -0.5 ) + 0.5;
    if ( any( uv < 0.0 ) || any( uv > 1.0 ) || clip.z < 0.0 || clip.z > 1.0 )
        return 1.0;
    // World -> clip scale per axis (row-vector mul, so the columns of RainViewProj).
    const float sx = length( float3( w.RainViewProj._11, w.RainViewProj._21, w.RainViewProj._31 ) );
    const float sy = length( float3( w.RainViewProj._12, w.RainViewProj._22, w.RainViewProj._32 ) );
    const float sz = length( float3( w.RainViewProj._13, w.RainViewProj._23, w.RainViewProj._33 ) );
    const float2 r = float2( sx, sy ) * 50.0;    // 0.5 m in uv
    const float z = clip.z - ( 0.0001 + 50.0 * sz );   // 0.5 m bias: a puff just under an eave still counts as covered
    float sum = rainMap.SampleCmpLevelZero( rainCmp, uv, z );
    sum += rainMap.SampleCmpLevelZero( rainCmp, uv + float2(  r.x,  r.y ), z );
    sum += rainMap.SampleCmpLevelZero( rainCmp, uv + float2( -r.x,  r.y ), z );
    sum += rainMap.SampleCmpLevelZero( rainCmp, uv + float2(  r.x, -r.y ), z );
    sum += rainMap.SampleCmpLevelZero( rainCmp, uv + float2( -r.x, -r.y ), z );
    return sum * 0.2;
}

// Alpha-blended particles (smoke, ground mist, dust, steam) are Gothic's unlit vertex colours: they glowed at
// full brightness at night and kept their clear-day tint in rain. Under open sky they now follow the light:
// greyer, darker and thinner in rain or overcast, warmer while the sun is low, dim and cool at night. Clear day
// is left exactly as before, and so is everything under a roof or in an indoor world (local lights rule there).
// Additive and multiplicative particles (fire, magic, glows) never come here. Idea from the MarcoMarwin fork.
float3 ApplyParticleWeather( TransparencyWeather w, float3 rgb, inout float alpha, float exposure )
{
    const float night = saturate( -w.SunHeight * 4.0 );   // same ramp as the sky's stars
    const float dusk = smoothstep( 0.2, 0.0, w.SunHeight ) * ( 1.0 - night );
    const float rain = saturate( w.RainFx ) * exposure;
    const float weather = max( rain, saturate( w.Overcast ) * 0.65 * exposure );

    // Rain / overcast: colour drains toward the grey of the weather sky, and the haze dims the puff
    const float luma = dot( rgb, float3( 0.2126, 0.7152, 0.0722 ) );
    rgb = lerp( rgb, luma * w.WeatherTint, weather * 0.7 );
    rgb *= lerp( 1.0, 0.72, weather * ( 1.0 - night ) );
    alpha *= lerp( 1.0, 0.75, rain );   // rain beats smoke and mist down

    // Low sun (less of it under a grey sky), then night: moon and sky light only
    rgb *= lerp( float3( 1.0, 1.0, 1.0 ), float3( 1.0, 0.82, 0.64 ), dusk * 0.6 * exposure * ( 1.0 - weather ) );
    rgb *= lerp( float3( 1.0, 1.0, 1.0 ), float3( 0.28, 0.32, 0.40 ), night * exposure );
    return rgb;
}

float4 PSMain( VS_OUT i ) : SV_TARGET
{
    float4 c = tx.Sample( smp, i.uv ) * i.dif;   // color = texture * particle diffuse (blend picks add/alpha/mul)
    float3 s = saturate( c.rgb );
    float3 lin = SrgbToLinear( s );   // linearize rgb for the linear HDR buffer (emissive)
    [branch] if ( FogMode == TF_MODE_BLEND && TransparencyFrameIndex != 0xFFFFFFFFu )
    {
        const TransparencyWeather w = LoadTransparencyWeather( TransparencyFrameIndex );
        // Clear day: nothing to do, and the exposure taps are skipped
        [branch] if ( w.WeatherActive != 0u && ( w.RainFx > 0.0 || w.Overcast > 0.0 || w.SunHeight < 0.2 ) )
            lin = ApplyParticleWeather( w, lin, c.a, ParticleSkyExposure( w, i.center ) );
    }
    return float4( FinishTransparentColor( TransparencyFrameIndex, FogMode, i.clip.xy, i.wpos,
        s, lin, c.a ), c.a );
}
