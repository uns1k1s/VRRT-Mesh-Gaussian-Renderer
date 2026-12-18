#ifndef VRRT_RASTER_IDENTITY_HLSLI
#define VRRT_RASTER_IDENTITY_HLSLI

// The CPU rejects owner 65535 and larger before rasterization. Gaussian data
// without a source owner uses that reserved code and retains its original proxy key.
static const uint RasterUnownedGaussian = 65535u;
uint RasterOwner(uint word)
{
    uint owner = word & 0xffffu;
    return owner == RasterUnownedGaussian ? 0xfffffffeu : owner;
}

#endif
