// Publish shares one set of primary inputs per active source pixel.
groupshared VrrtPixelSamplingInputs sharedSamplingInputs[VRRT_PUBLISH_THREADS];

void VrrtStorePixelSamplingInputs(uint lane, VrrtPixelSamplingInputs input)
{
    sharedSamplingInputs[lane] = input;
}

VrrtPixelSamplingInputs VrrtReadPixelSamplingInputs(uint lane)
{
    return sharedSamplingInputs[lane];
}
