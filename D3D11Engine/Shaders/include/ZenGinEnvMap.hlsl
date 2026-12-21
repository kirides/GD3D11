// ZenGin's env stage coordinates (zRenderManager.cpp SetTextureTransform): the camera-space reflection vector, a 3D
// coordinate, through the stage's texture matrix.
#ifndef ZENGIN_ENV_MAP_HLSL
#define ZENGIN_ENV_MAP_HLSL

// zSHD_TCMOD_ENVIRONMENT. The matrix's (0.5, 0.5) row meets the vector's z, so this is not the usual sphere map.
float2 ZenGinEnvUv( float3 reflView )
{
    return 0.5f * ( reflView.xy + reflView.z );
}

// zSHD_TCMOD_TURB (water): the camera matrix undoes the camera space, leaving the world vector's x and y
float2 ZenGinWaterEnvUv( float3 reflWorld )
{
    return reflWorld.xy;
}

#endif
