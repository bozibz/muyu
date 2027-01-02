/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * muyu_ane_gate.h: Espresso / CoreML DualCheck numerical verifier and CPU
 * reference fallback gate for Xiaomi Pad 7 Pro ("muyu", SM8635).
 *
 * Persists PROMOTED_NPU / DEMOTED_CPU decisions to
 * /var/db/muyu-ane/gate_status.tsv (configurable for offline host tests) and
 * enforces automatic CPU reference fallback on NaN, Inf, layout mismatch, or
 * absolute/relative tolerance violations.
 */
#ifndef MUYU_ANE_GATE_H
#define MUYU_ANE_GATE_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace muyu_ane {

static constexpr const char *kDefaultGateStatusPath = "/var/db/muyu-ane/gate_status.tsv";

enum class GateDecision {
    PROBING      = 0,
    PROMOTED_NPU = 1,
    DEMOTED_CPU  = 2,
};

const char *gate_decision_str(GateDecision d);
GateDecision parse_gate_decision(const std::string &s);

struct TensorCompareSpec {
    uint32_t elements         = 0u;
    uint32_t logical_w        = 0u;
    uint32_t logical_rows     = 0u;
    bool     is_f32           = true;
    uint32_t row_stride_bytes = 0u; /* 0 = tightly packed */
};

struct DualCheckThresholds {
    double   max_abs_tol           = 0.05;
    double   max_rel_tol           = 0.05;
    double   rel_denom_floor       = 1e-3;
    double   zero_ref_abs_tol      = 1e-3;
    double   min_cosine            = 0.999;
    double   min_norm_ratio        = 0.95;
    double   max_norm_ratio        = 1.05;
    uint32_t required_probe_passes = 3u;
};

struct CompareResult {
    bool        ok               = false;
    bool        has_non_finite   = false;
    double      min_cosine       = 1.0;
    double      worst_max_abs    = 0.0;
    double      worst_max_rel    = 0.0;
    double      worst_rel_l2     = 0.0;
    double      worst_norm_ratio = 1.0;
    size_t      worst_tensor     = 0u;
    size_t      worst_elem       = 0u;
    std::string note;
};

struct GateEntry {
    std::string  hash;
    GateDecision state          = GateDecision::PROBING;
    uint32_t     pass_cnt       = 0u;
    double       last_min_cos   = 0.0;
    double       last_max_abs   = 0.0;
    double       last_max_rel   = 0.0;
    std::string  runtime_fp;
    std::string  note;
};

struct DualCheckOutcome {
    GateDecision  decision         = GateDecision::PROBING;
    bool          use_cpu_fallback = true;
    bool          persisted        = false;
    CompareResult compare;
    int status = 0; // Nonzero if the reference cannot authorize either output.
};

struct ExecutionResult {
    bool                       used_npu     = false;
    bool                       cpu_fallback = false;
    GateDecision               decision     = GateDecision::PROBING;
    CompareResult              compare;
    std::vector<std::vector<uint8_t>> outputs;
    int status = 0; // Nonzero implies no outputs and neither runner selected.
};

/* IEEE-754 binary16 conversion helpers */
float    f16_bits_to_f32(uint16_t h);
uint16_t f32_to_f16_bits(float v);

/* Standalone strict tensor comparison */
CompareResult compare_tensors(
    const std::vector<std::vector<uint8_t>> &npu_raw,
    const std::vector<std::vector<uint8_t>> &cpu_raw,
    const std::vector<TensorCompareSpec> &specs,
    const DualCheckThresholds &thresholds = DualCheckThresholds{});

/* Check whether all finite values exist across a set of output buffers */
bool outputs_all_finite(
    const std::vector<std::vector<uint8_t>> &raw,
    const std::vector<TensorCompareSpec> &specs,
    size_t *out_bad_tensor = nullptr,
    size_t *out_bad_elem = nullptr);

class MuyuAneGate {
public:
    struct Config {
        std::string         status_tsv_path = kDefaultGateStatusPath;
        std::string         runtime_fp      = "muyu-ane-v2";
        DualCheckThresholds thresholds;
    };

    using RunnerFn = std::function<int(std::vector<std::vector<uint8_t>> &out_buffers,
                                       bool *out_transient_error)>;

    explicit MuyuAneGate(const Config &cfg);

    /* Query current cached entry (loads from TSV on first access; invalidates on runtime_fp change) */
    GateEntry lookup(const std::string &model_hash);

    /* Explicit reload / save of gate_status.tsv */
    bool reload();
    bool save();

    /*
     * Evaluate a DualCheck run comparing NPU output against CPU reference output.
     * - An invalid CPU reference returns an error without recording a decision.
     * - Matching output increments pass_cnt and promotes to PROMOTED_NPU once
     *   pass_cnt >= required_probe_passes.
     * - Non-finite (NaN/Inf) or tolerance violation immediately marks DEMOTED_CPU
     *   and requests CPU fallback.
     * - Transient NPU execution error falls back to CPU without persisting DEMOTED_CPU.
     */
    DualCheckOutcome evaluate_dual_check(
        const std::string &model_hash,
        const std::vector<std::vector<uint8_t>> &npu_outputs,
        const std::vector<std::vector<uint8_t>> &cpu_outputs,
        const std::vector<TensorCompareSpec> &specs,
        int npu_exec_status = 0,
        bool transient_npu_error = false);

    /*
     * High-level gated execution helper:
     * - An absent or failed required reference leaves outputs empty and
     *   returns a nonzero status even if it wrote matching bytes.
     * - DEMOTED_CPU: executes cpu_ref_fn only.
     * - PROMOTED_NPU: executes npu_fn; falls back to cpu_ref_fn on runtime error or NaN/Inf.
     * - PROBING: executes both npu_fn and cpu_ref_fn, verifies via evaluate_dual_check,
     *   and returns CPU output on mismatch/NaN/error or verified NPU output on match.
     */
    ExecutionResult execute_with_gate(
        const std::string &model_hash,
        const RunnerFn &npu_fn,
        const RunnerFn &cpu_ref_fn,
        const std::vector<TensorCompareSpec> &specs);

    std::unordered_map<std::string, GateEntry> snapshot();

private:
    bool load_unlocked();
    bool save_unlocked() const;
    static std::string sanitize_field(const std::string &s);

    Config                                     cfg_;
    mutable std::mutex                         mu_;
    bool                                       loaded_ = false;
    std::unordered_map<std::string, GateEntry> entries_;
};

} // namespace muyu_ane

#endif /* MUYU_ANE_GATE_H */
