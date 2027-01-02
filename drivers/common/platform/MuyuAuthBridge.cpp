/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MuyuAuthBridge.cpp — IOResources startup coordinator for SM8635 (muyu)
 * Apple Services & Auth stand-in components inside ARMPlatformStandIn:
 *   1. FairPlayIdentity platform serial/MLB publication (gated by fp-identity /
 *      platform-serial / fp-synthetic-seed)
 *   2. MinimalAppleACM deferred probe (gated by acm=1|2|3, default 0)
 *   3. MinimalAppleSEP deferred probe (gated by sep=1|2|3, default 0;
 *      sep-acm=0|1, sep-qtee=0|1)
 *   4. Runtime MinimalAppleSEP <-> MinimalAppleACM bridge registration
 *      (acyclic lock order: AKS -> ACM -> SEP, automatic degradation)
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>

#include "MinimalAppleACM.h"
#include "MinimalAppleSEP.h"
#include "MinimalAppleSEPBackend.h"
#include "MinimalAppleSEPRegistry.h"

extern "C" void muyu_fp_publish_platform_properties(void) __attribute__((weak_import));

namespace {

int32_t muyuAcmBridgeIsReady(void *)
{
    return minimal_acm_is_ready_kernel();
}

int32_t muyuAcmBridgeCopyPassphrase(void *, const uint8_t handle[16],
                                    uint8_t *outPass, size_t outCap, size_t *outLen)
{
    return minimal_acm_copy_passphrase_kernel(handle, outPass, outCap, outLen);
}

int32_t muyuAcmBridgeAttachVerified(void *, const uint8_t handle[16],
                                    const uint8_t *pass, size_t passLen)
{
    return minimal_acm_attach_verified_passphrase_kernel(handle, pass, passLen);
}

const MinimalSepAcmBridgeOps kMuyuSepAcmBridgeOps = {
    muyuAcmBridgeIsReady,
    muyuAcmBridgeCopyPassphrase,
    muyuAcmBridgeAttachVerified,
};

}  // namespace

class MuyuAuthBridge final : public IOService {
    OSDeclareDefaultStructors(MuyuAuthBridge)
public:
    bool start(IOService *provider) override
    {
        if (!IOService::start(provider)) {
            return false;
        }
        if (&muyu_fp_publish_platform_properties) {
            muyu_fp_publish_platform_properties();
        }
        // Register bridge ops before starting SEP so initial audit reflects live ACM state.
        minimal_sep_register_acm_bridge_kernel(&kMuyuSepAcmBridgeOps, nullptr);
        minimal_appleacm_probe();
        minimal_applesep_probe();

        setProperty("MuyuAcmState", static_cast<uint32_t>(minimal_appleacm_stats[0]), 32);
        setProperty("MuyuAcmMode", static_cast<uint32_t>(minimal_appleacm_stats[1]), 32);
        setProperty("MuyuSepState", static_cast<uint32_t>(minimal_applesep_stats[0]), 32);
        setProperty("MuyuSepMode", static_cast<uint32_t>(minimal_applesep_stats[1]), 32);
        setProperty("MuyuSepBackend", static_cast<uint32_t>(minimal_applesep_stats[2]), 32);
        registerService();
        return true;
    }
};
OSDefineMetaClassAndStructors(MuyuAuthBridge, IOService)
