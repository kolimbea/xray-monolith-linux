// xrn_air_scatter.h: X-Ray Native Realistic: how strongly sunlit air shines, for the passes of xrn_air.h
#ifndef XRN_AIR_SCATTER_H
#define XRN_AIR_SCATTER_H
#define XRN_AIR_FOG_SUN 0.08f // the weathers' fog colour holds much of the sun already
// the night sky has no haze painted in: trees with the moon's haze before them would shine brighter than the sky behind
#define XRN_AIR_FOG_MOON 0.1f
#define XRN_AIR_DUST_SUN 0.25f // light colours are irradiance / pi, scattering spreads over 4 pi
#endif
