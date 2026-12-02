// The kernel's GPU driver (HakiosGPU) through its IOKit user client: the requests as struct-method calls whose
// selector is the request's number, and a buffer's memory as the client memory of the type that is its handle. The
// same as hakios's tools/mesa/hakios-drm/hakios.drm.c does for freedreno.
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <mach/mach_time.h>

#include <cerrno>
#include <cstdio>
#include <mutex>
#include <unordered_set>

#include "hakios-metal/gpu.hpp"

namespace hakios::metal {

namespace {

class KernelGpu : public Transport {
public:
    explicit KernelGpu(io_connect_t c) : c_(c) {
        mach_timebase_info(&timebase_);
        // Query SapphireGPU GET_PARAM 0x1000 (gpool_enabled): when the 1 GiB GPU pool
        // (0x100000000..0x140000000) is active, IOConnectMapMemory64 MUST pass
        // kIOMapWriteCombineCache because IOUserClient::mapClientMemory64 overwrites
        // the low 12 bits (including kIOMapCacheMask) of clientMemoryForType's *options.
        MsmParam p{kPipe3D, 0x1000u, 0, 0, 0};
        size_t out = sizeof(p);
        if (IOConnectCallStructMethod(c_, kGetParam, &p, sizeof(p), &p, &out) == KERN_SUCCESS) {
            wcBuffers_ = (p.value != 0);
        }
    }
    ~KernelGpu() override { IOServiceClose(c_); }

    int call(uint32_t request, void* data, size_t size) override {
        size_t returned = size;
        kern_return_t r = IOConnectCallStructMethod(c_, request, data, size, data, &returned);
        switch (r) {
        case KERN_SUCCESS:
            if (wcBuffers_) {
                if (request == kHakiosSurface && size >= sizeof(HakiosSurface)) {
                    const auto* s = reinterpret_cast<const HakiosSurface*>(data);
                    if (s->handle != 0 && s->handle != kHakiosDescribe) {
                        std::lock_guard<std::mutex> lk(handleMu_);
                        surfaceHandles_.insert(s->handle);
                    }
                } else if (request == kGemNew && size >= sizeof(MsmGemNew)) {
                    const auto* n = reinterpret_cast<const MsmGemNew*>(data);
                    std::lock_guard<std::mutex> lk(handleMu_);
                    surfaceHandles_.erase(n->handle);
                } else if (request == kGemClose && size >= sizeof(DrmGemClose)) {
                    const auto* cl = reinterpret_cast<const DrmGemClose*>(data);
                    std::lock_guard<std::mutex> lk(handleMu_);
                    surfaceHandles_.erase(cl->handle);
                }
            }
            return 0;
        case kIOReturnNoMemory: return ENOMEM;
        case kIOReturnBadArgument: return EINVAL;
        case kIOReturnTimeout: return ETIMEDOUT;
        case kIOReturnBusy: return EBUSY;
        case kIOReturnNotFound: return ENOENT;
        case kIOReturnUnsupported: return ENOSYS;
        default:
            // the kernel's own answer would be lost in a plain EIO: a code no case names is a failure nobody has
            // looked at yet, so it is printed where it happens
            fprintf(stderr, "hakios-metal: the driver's request %u answered %#x\n", request, unsigned(r));
            return EIO;
        }
    }

    void* map(uint32_t handle, uint64_t) override {
        mach_vm_address_t address = 0;
        mach_vm_size_t size = 0;
        bool isSurface = false;
        if (wcBuffers_) {
            std::lock_guard<std::mutex> lk(handleMu_);
            isSurface = surfaceHandles_.count(handle) != 0;
        }
        // Pool BOs live outside XNU DRAM and must request kIOMapWriteCombineCache explicitly
        // (matching redwood_drm.c); IOSurface BOs remain cacheable kernel memory.
        IOOptionBits opts = kIOMapAnywhere | (wcBuffers_ && !isSurface ? kIOMapWriteCombineCache : 0);
        if (IOConnectMapMemory64(c_, handle, mach_task_self(), &address, &size, opts) != KERN_SUCCESS) {
            return nullptr;
        }
        return reinterpret_cast<void*>(uintptr_t(address));
    }

    void unmap(uint32_t handle, void* address) override {
        IOConnectUnmapMemory64(c_, handle, mach_task_self(), mach_vm_address_t(uintptr_t(address)));
    }

    int64_t nowNs() override {
        // the driver's deadlines are of mach_continuous_time (drivers/gpu/hakios.gpu.cpp, millisecondsUntil)
        return int64_t(mach_continuous_time() * timebase_.numer / timebase_.denom);
    }

    bool canPool() const override { return true; }

private:
    io_connect_t c_;
    mach_timebase_info_data_t timebase_{};
    bool wcBuffers_ = false;
    std::mutex handleMu_;
    std::unordered_set<uint32_t> surfaceHandles_;
};

}  // namespace

std::unique_ptr<Transport> openKernelGpu(std::string* why) {
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("SapphireGPU"));
    if (s == 0) {
        s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("HakiosGPU"));
    }
    if (s == 0) {
        *why = "no SapphireGPU or HakiosGPU service: the kernel has not started the GPU (gpu=1, the firmware in fw-gpu/, the phone)";
        return nullptr;
    }
    io_connect_t c = 0;
    kern_return_t r = IOServiceOpen(s, mach_task_self(), 0, &c);
    IOObjectRelease(s);
    if (r != KERN_SUCCESS) {
        *why = "HakiosGPU would not open: error " + std::to_string(r);
        return nullptr;
    }
    return std::unique_ptr<Transport>(new KernelGpu(c));
}

}  // namespace hakios::metal
