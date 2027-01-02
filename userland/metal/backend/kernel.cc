// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "kernel.h"
#include "../shader_abi.h"

#include <atomic>

namespace kernel {

static io_connect_t connection;
static GpuInfo facts;
static std::atomic<bool> useSilentSelectors{true};

bool connect(io_service_t accelerator) {
    if (IOServiceOpen(accelerator, mach_task_self(), GpuOpenType, &connection) != KERN_SUCCESS)
        return false;
    if (call(GpuMethodInfo, nullptr, 0, &facts, sizeof(facts)) == KERN_SUCCESS && facts.chip_id == shader::chipID &&
        facts.uche_trap_base == shader::ucheTrapBase)
        return true;
    IOServiceClose(connection);
    return false;
}

const GpuInfo &info() { return facts; }
const GpuPage *page() { return reinterpret_cast<const GpuPage *>(facts.page); }

kern_return_t call(GpuMethod method, const void *in, size_t inBytes, void *out, size_t outBytes) {
    const uint32_t legacy = uint32_t(method);
    const uint32_t wire = useSilentSelectors.load(std::memory_order_acquire) ? wireSelector(method) : legacy;
    size_t returned = outBytes;
    kern_return_t result = IOConnectCallMethod(connection, wire, nullptr, 0, in, inBytes, nullptr, nullptr, out, out ? &returned : nullptr);
    if (result == kIOReturnUnsupported && wire != legacy && method != GpuMethodBind) {
        returned = outBytes;
        result = IOConnectCallMethod(connection, legacy, nullptr, 0, in, inBytes, nullptr, nullptr, out, out ? &returned : nullptr);
        if (result != kIOReturnUnsupported)
            useSilentSelectors.store(false, std::memory_order_release);
    }
    return result == KERN_SUCCESS && returned != outBytes ? kIOReturnBadMessageID : result;
}

kern_return_t callRaw(uint32_t selector, const void *in, size_t inBytes, void *out, size_t outBytes) {
    size_t returned = outBytes;
    const kern_return_t result = IOConnectCallMethod(connection, selector, nullptr, 0, in, inBytes, nullptr, nullptr, out, out ? &returned : nullptr);
    return result == KERN_SUCCESS && returned != outBytes ? kIOReturnBadMessageID : result;
}

}  // namespace kernel
