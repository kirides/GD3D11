#ifndef SSR_THICKNESS_HLSL
#define SSR_THICKNESS_HLSL

// Largest depth gap (world units) a screen-space ray may have behind a surface and still count as a hit. Cubic: up to
// 10 m (35) a ray behind a creature can't smear its outline; from ~21 m (350) the smear is too small to notice.
float SsrHitThickness( float viewZ )
{
    const float z = viewZ * 0.001f;
    return clamp( z * z * z * 35.0f, 15.0f, 350.0f );
}

#endif // SSR_THICKNESS_HLSL
