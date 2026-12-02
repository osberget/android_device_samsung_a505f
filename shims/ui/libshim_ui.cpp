//
// Copyright (C) 2026 The LineageOS Project
//
// SPDX-License-Identifier: Apache-2.0
//

#include <ui/GraphicBufferMapper.h>

namespace android {

#ifdef __LP64__
extern "C" status_t _ZN7android19GraphicBufferMapper9lockAsyncEPK13native_handlemmRKNS_4RectEPPviPiS9_(
#else
extern "C" status_t _ZN7android19GraphicBufferMapper9lockAsyncEPK13native_handleyyRKNS_4RectEPPviPiS9_(
#endif
        void* thisptr, buffer_handle_t handle, uint64_t producerUsage, uint64_t consumerUsage,
        const Rect& bounds, void** vaddr, int fenceFd, int32_t* outBytesPerPixel,
        int32_t* outBytesPerStride) {
    auto* mapper = reinterpret_cast<GraphicBufferMapper*>(thisptr);
    if (outBytesPerPixel) *outBytesPerPixel = -1;
    if (outBytesPerStride) *outBytesPerStride = -1;
    return mapper->lockAsync(handle, producerUsage, consumerUsage, bounds, vaddr, fenceFd);
}

}  // namespace android
