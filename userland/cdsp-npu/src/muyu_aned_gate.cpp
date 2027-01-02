/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "muyu_aned_gate.h"
#include "muyu_ane_gate.h"
#include "muyu_compute.h"

#include <cstring>
#include <string>
#include <vector>

extern "C" int muyu_aned_gate_selftest(const char *module, const char *status_path,
                                        char *decision, size_t decision_size,
                                        int *used_npu, unsigned long long *hmx_calls)
{
    if (!module || !*module || !decision || decision_size == 0u || !used_npu || !hmx_calls)
        return -22;
    *used_npu = 0;
    *hmx_calls = 0u;
    const size_t count = 1024u;
    std::vector<uint16_t> a(count, 0x3c00u), b(count, 0x3c00u), npu(count, 0u), cpu(count, 0x5000u);
    unsigned long long calls = 0u;
    muyu_ane::MuyuAneGate::Config cfg;
    cfg.status_tsv_path = (status_path && *status_path) ? status_path : muyu_ane::kDefaultGateStatusPath;
    cfg.runtime_fp = "muyu-aned-selftest-v2";
    muyu_ane::MuyuAneGate gate(cfg);

    muyu_ane::MuyuAneGate::RunnerFn npu_fn = [&](std::vector<std::vector<uint8_t>> &out, bool *transient) {
        int rc = muyu_hmx_gemm_f16_split(module, 32u, 32u, 32u, a.data(), count, b.data(), count,
                                         npu.data(), count, reinterpret_cast<uint64_t *>(&calls));
        *hmx_calls = calls;
        if (rc != 0) {
            if (transient) *transient = true;
            return rc;
        }
        std::vector<uint8_t> bytes(npu.size() * sizeof(uint16_t));
        std::memcpy(bytes.data(), npu.data(), bytes.size());
        out.push_back(std::move(bytes));
        return 0;
    };
    muyu_ane::MuyuAneGate::RunnerFn cpu_fn = [&](std::vector<std::vector<uint8_t>> &out, bool *) {
        std::vector<uint8_t> bytes(cpu.size() * sizeof(uint16_t));
        std::memcpy(bytes.data(), cpu.data(), bytes.size());
        out.push_back(std::move(bytes));
        return 0;
    };
    muyu_ane::TensorCompareSpec spec;
    spec.elements = static_cast<uint32_t>(count);
    spec.is_f32 = false;
    const auto result = gate.execute_with_gate(
        "muyu-aned-selftest-32x32-f16", npu_fn, cpu_fn, {spec});
    const char *name = muyu_ane::gate_decision_str(result.decision);
    std::strncpy(decision, name ? name : "UNKNOWN", decision_size - 1u);
    decision[decision_size - 1u] = '\0';
    *used_npu = result.used_npu ? 1 : 0;
    if (result.status) return result.status;
    return result.outputs.empty() ? -5 : 0;
}
