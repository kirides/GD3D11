#ifndef D3D12_WIND_HLSL
#define D3D12_WIND_HLSL
// Local-space wind sway ported verbatim (math-for-math) from the D3D11 SHD_WIND/SHD_INFLUENCE blocks in
// Shaders/VS_ExInstancedObj.hlsl. Pure functions taking explicit parameters (no globals) so any D3D12 shader
// can reuse them without having to declare an identical constant buffer — the caller owns its own WindCB.

static const float kWindTrunkStiffness = 0.12f;   // bottom 12% of height stays put, tree-trunk-like
static const float kWindPhaseVariation = 0.40f;
static const float kWindStrengthMult   = 16.0f;   // internal scale-up of the CPU windStrength value
// D3D12RayTracing.cpp's SwayReach mirrors kWindStrengthMult, the wave peak and kHeroAffectStrength
static const float kWindPI2            = 6.283185f;

float WindInstancePhaseOffset( float4x4 instMatrix, float maxHeightValue )
{
    // Deterministic per-instance pseudo-random phase, seeded from the instance's world matrix + max height.
    float seed = dot( float3( instMatrix._11, instMatrix._22, instMatrix._33 ), float3( 12.9898, 78.233, 53.539 ) ) + maxHeightValue;
    return frac( sin( seed ) * 43758.5453 ) * kWindPhaseVariation;
}

// Local-space offset to add to a vertex swaying in the wind (flags, foliage, leaves).
float3 ApplyTreeWind( float3 localPos, float3 direction, float heightNorm, float timeSec, float4x4 instMatrix, float maxHeightValue, float windStrength )
{
    float shouldAffect   = saturate( sign( heightNorm - kWindTrunkStiffness + 0.0001f ) );
    float instancePhase  = WindInstancePhaseOffset( instMatrix, maxHeightValue ) * kWindPI2;
    float adjustedHeight = saturate( ( heightNorm - kWindTrunkStiffness ) / ( 1.0 - kWindTrunkStiffness ) ) * shouldAffect;
    float heightFactor   = pow( adjustedHeight, 2.6f );

    float mainWave       = sin( timeSec * 1.0 + heightNorm * 3.0 + instancePhase ) * 0.8;
    float secondaryWave  = cos( timeSec * 0.7 + heightNorm * 5.0 + instancePhase * 1.5 ) * 0.80;
    float inertiaEffect  = sin( timeSec * 0.3 + heightNorm * 8.0 ) * 0.1;
    float topSmoothing   = smoothstep( 0.7, 0.9, adjustedHeight );
    float combinedWave   = ( mainWave + secondaryWave * 0.5 ) * ( 1.0 - topSmoothing * 0.3 ) + inertiaEffect * topSmoothing;
    float leafTurbulence = ( sin( timeSec * 4.0 + localPos.x * 15.0 ) + cos( timeSec * 3.7 + localPos.z * 12.0 ) ) * 0.05 * topSmoothing;

    // `direction` is the WORLD wind direction but the offset is added in object space; bring it into object space
    // (row-vector matrix here, so world -> local is mul( M, d ) for rotation * uniform scale) so every instance sways
    // along the same world gust instead of along its own yaw. normalize keeps the world amplitude at scale * |offset|.
    float3 dirLocal = normalize( mul( (float3x3)instMatrix, direction ) );
    return dirLocal * windStrength * kWindStrengthMult * ( combinedWave + leafTurbulence ) * heightFactor;
}

static const float kHeroAffectRange    = 100.0f;
static const float kHeroAffectStrength = 38.0f;

// Local-space displacement pushing a vertex away from the player ("hero moves the bushes").
// float3x4 overloads for the VOB instance stream. Vegetation keeps the float4x4 forms — its stream is
// transposed on upload and is not the same layout.
float WindInstancePhaseOffset( float3x4 instMatrix, float maxHeightValue )
{
    float seed = dot( float3( instMatrix._11, instMatrix._22, instMatrix._33 ), float3( 12.9898, 78.233, 53.539 ) ) + maxHeightValue;
    return frac( sin( seed ) * 43758.5453 ) * kWindPhaseVariation;
}

float3 ApplyTreeWindEx( float3 localPos, float3 direction, float heightNorm, float timeSec, float3x4 instMatrix, float maxHeightValue, float windStrength, bool smooth )
{
    float shouldAffect   = saturate( sign( heightNorm - kWindTrunkStiffness + 0.0001f ) );
    float instancePhase  = WindInstancePhaseOffset( instMatrix, maxHeightValue ) * kWindPI2;
    float adjustedHeight = saturate( ( heightNorm - kWindTrunkStiffness ) / ( 1.0 - kWindTrunkStiffness ) ) * shouldAffect;
    float heightFactor   = pow( adjustedHeight, 2.6f );

    float mainWave       = sin( timeSec * 1.0 + heightNorm * 3.0 + instancePhase ) * 0.8;
    float secondaryWave  = cos( timeSec * 0.7 + heightNorm * 5.0 + instancePhase * 1.5 ) * 0.80;
    float inertiaEffect  = sin( timeSec * 0.3 + heightNorm * 8.0 ) * 0.1;
    float topSmoothing   = smoothstep( 0.7, 0.9, adjustedHeight );
    float combinedWave   = ( mainWave + secondaryWave * 0.5 ) * ( 1.0 - topSmoothing * 0.3 ) + inertiaEffect * topSmoothing;
    float leafTurbulence = ( sin( timeSec * 4.0 + localPos.x * 15.0 ) + cos( timeSec * 3.7 + localPos.z * 12.0 ) ) * 0.05 * topSmoothing;
    if ( smooth ) leafTurbulence = 0;   // per-vertex noise: no coherent gradient for normal probes

    // `direction` is the WORLD wind direction but the offset is added in object space and then goes through the
    // instance matrix (world = mul( M, p )), which rotated it by each instance's yaw. World -> local for a direction is
    // mul( d, M ) (the transpose, for rotation * uniform scale); normalize keeps the world amplitude at scale * |offset|.
    float3 dirLocal = normalize( mul( direction, (float3x3)instMatrix ) );
    return dirLocal * windStrength * kWindStrengthMult * ( combinedWave + leafTurbulence ) * heightFactor;
}

float3 ApplyTreeWind( float3 localPos, float3 direction, float heightNorm, float timeSec, float3x4 instMatrix, float maxHeightValue, float windStrength )
{
    return ApplyTreeWindEx( localPos, direction, heightNorm, timeSec, instMatrix, maxHeightValue, windStrength, false );
}

float3 ApplyHeroInfluence( float3 playerPosWS, float3 vertexLocalPos, float minHeightValue, float maxHeightValue, float4x4 instWorldMatrix )
{
    float heightRange      = max( maxHeightValue - minHeightValue, 0.001 );
    float vertexHeightNorm = saturate( ( vertexLocalPos.y - minHeightValue ) / heightRange );
    float heightMask       = smoothstep( 0.14, 0.16, vertexHeightNorm );   // only the top ~85% of height reacts

    float3 vertexWorldPos = mul( float4( vertexLocalPos, 1.0 ), instWorldMatrix ).xyz;
    float3 toVertex = vertexWorldPos - playerPosWS;

    // Branch instead of normalize(): normalize(~0) is Inf/NaN when the vertex sits on top of the player.
    float toVertexLen = length( toVertex );
    float3 displaceDirWorld = toVertexLen >= 0.001 ? ( toVertex / toVertexLen ) : float3( 0, 1, 0 );

    float distanceXZ = length( toVertex.xz );
    float distanceFactor = exp( -(distanceXZ * distanceXZ) / (1.8 * kHeroAffectRange * kHeroAffectRange) );

    float influence = distanceFactor * vertexHeightNorm * heightMask;
    float randomOffset = frac( sin( dot( vertexLocalPos.xz, float2( 12.9898, 78.233 ) ) ) * 43758.5453 );
    influence *= 0.9 + 0.1 * randomOffset;

    // World -> local for a direction under this row-vector matrix (world = mul( p, M )) is mul( M, d ) for rotation *
    // uniform scale; mul( d, M ) is local -> world and rotated the push by the instance's yaw a second time.
    float3 displaceDirLocal = normalize( mul( (float3x3)instWorldMatrix, displaceDirWorld ) );
    return displaceDirLocal * kHeroAffectStrength * influence;
}

float3 ApplyHeroInfluenceEx( float3 playerPosWS, float3 vertexLocalPos, float minHeightValue, float maxHeightValue, float3x4 instWorldMatrix, bool smooth )
{
    float heightRange      = max( maxHeightValue - minHeightValue, 0.001 );
    float vertexHeightNorm = saturate( ( vertexLocalPos.y - minHeightValue ) / heightRange );
    float heightMask       = smoothstep( 0.14, 0.16, vertexHeightNorm );

    float3 vertexWorldPos = mul( instWorldMatrix, float4( vertexLocalPos, 1.0 ) );
    float3 toVertex = vertexWorldPos - playerPosWS;

    float toVertexLen = length( toVertex );
    float3 displaceDirWorld = toVertexLen >= 0.001 ? ( toVertex / toVertexLen ) : float3( 0, 1, 0 );

    float distanceXZ = length( toVertex.xz );
    float distanceFactor = exp( -(distanceXZ * distanceXZ) / (1.8 * kHeroAffectRange * kHeroAffectRange) );

    float influence = distanceFactor * vertexHeightNorm * heightMask;
    float randomOffset = smooth ? 0.5 : frac( sin( dot( vertexLocalPos.xz, float2( 12.9898, 78.233 ) ) ) * 43758.5453 );   // smooth: per-vertex hash has no usable gradient
    influence *= 0.9 + 0.1 * randomOffset;

    // World -> local for a direction under world = mul( M, p ) is mul( d, M ) (the transpose, for rotation * uniform
    // scale). mul( M, d ) is local -> world, which rotated the push by the instance's yaw a second time: a bush turned
    // 180 degrees bent toward the player.
    float3 displaceDirLocal = normalize( mul( displaceDirWorld, (float3x3)instWorldMatrix ) );
    return displaceDirLocal * kHeroAffectStrength * influence;
}

float3 ApplyHeroInfluence( float3 playerPosWS, float3 vertexLocalPos, float minHeightValue, float maxHeightValue, float3x4 instWorldMatrix )
{
    return ApplyHeroInfluenceEx( playerPosWS, vertexLocalPos, minHeightValue, maxHeightValue, instWorldMatrix, false );
}

#endif // D3D12_WIND_HLSL
