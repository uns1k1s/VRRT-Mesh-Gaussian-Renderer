#ifndef MATERIAL_SURFEL_FILTER_HLSLI
#define MATERIAL_SURFEL_FILTER_HLSLI

// Binning and pixel evaluation must agree on which samples can contribute.
static const float kSurfelMinAlpha = 1.0 / 255.0;
static const float kSurfelScreenInvVariance = 2.0;

#endif
