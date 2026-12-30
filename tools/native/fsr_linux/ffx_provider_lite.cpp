// ffx_provider_lite.cpp -- WhiteRecomp's non-Windows build of the FidelityFX API (FSR 3.1 upscaler only): the
// provider registry of ffx-api/src/ffx_provider.cpp without the D3D12 driver-side providers, FSR2 and frame
// generation. Based on ffx_provider.cpp of the AMD FidelityFX SDK v1.1.4 (MIT license, see LICENSE.txt):
// Copyright (C) 2024 Advanced Micro Devices, Inc.

#include "ffx_provider.h"
#include "ffx_provider_fsr3upscale.h"

static const ffxProvider* const providers[] = {
    &ffxProvider_FSR3Upscale::Instance,
};
static constexpr size_t providerCount = sizeof(providers) / sizeof(providers[0]);

const ffxProvider* GetffxProvider(ffxStructType_t descType, uint64_t overrideId, void* device)
{
    (void)device;
    for (size_t i = 0; i < providerCount; ++i)
        if ((!overrideId || providers[i]->GetId() == overrideId) && providers[i]->CanProvide(descType))
            return providers[i];
    return nullptr;
}

const ffxProvider* GetAssociatedProvider(ffxContext* context)
{
    const InternalContextHeader* hdr = (const InternalContextHeader*)(*context);
    return hdr->provider;
}

uint64_t GetProviderVersions(ffxStructType_t descType, void* device, uint64_t capacity, uint64_t* versionIds, const char** versionNames)
{
    uint64_t count = 0;
    (void)device;
    for (size_t i = 0; i < providerCount; ++i)
    {
        if (count >= capacity) break;
        if (providers[i]->CanProvide(descType))
        {
            if (versionIds) versionIds[count] = providers[i]->GetId();
            if (versionNames) versionNames[count] = providers[i]->GetVersionName();
            count++;
        }
    }
    return count;
}

uint64_t GetProviderCount(ffxStructType_t descType, void* device)
{
    return GetProviderVersions(descType, device, UINT64_MAX, nullptr, nullptr);
}
