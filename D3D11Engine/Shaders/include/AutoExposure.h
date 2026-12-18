// Auto exposure meter limits, shared by D3D11 (hdr.h) and D3D12 (Tonemap.hlsl): applied to the adapted average
// luminance before the exposure divide.
#ifndef AUTO_EXPOSURE_H
#define AUTO_EXPOSURE_H

// subCamera = light the _SUB fog zones leave at the camera (1 = none): the meter ignores that darkening, so exposure
// never brightens a _SUB zone back up. A scene metering darker than target / darkCap gets no further boost.
float LimitMeteredLuminance( float lum, float target, float darkCap, float subCamera )
{
    lum /= clamp( subCamera, 0.05f, 1.0f );
    return max( lum, target / max( darkCap, 1.0f ) );
}

#endif
