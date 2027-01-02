/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * muyu_ane_gate.cpp: Espresso / CoreML DualCheck numerical verifier, automatic
 * CPU fallback gate, and atomic gate_status.tsv persistence for Xiaomi Pad 7 Pro
 * ("muyu", SM8635).
 */
#include "muyu_ane_gate.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <sys/stat.h>
#include <unistd.h>

namespace muyu_ane {

const char *gate_decision_str(GateDecision d)
{
    switch (d) {
    case GateDecision::PROMOTED_NPU: return "PROMOTED_NPU";
    case GateDecision::DEMOTED_CPU:  return "DEMOTED_CPU";
    default:                         return "PROBING";
    }
}

GateDecision parse_gate_decision(const std::string &s)
{
    if (s == "PROMOTED_NPU") return GateDecision::PROMOTED_NPU;
    if (s == "DEMOTED_CPU")  return GateDecision::DEMOTED_CPU;
    return GateDecision::PROBING;
}

float f16_bits_to_f32(uint16_t h)
{
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    const uint32_t exp  = (h >> 10) & 0x1Fu;
    uint32_t mant       = h & 0x03FFu;
    uint32_t bits       = 0u;

    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign;
        } else {
            int shift = 0;
            while ((mant & 0x0400u) == 0u) {
                mant <<= 1;
                ++shift;
            }
            mant &= 0x03FFu;
            const uint32_t e = static_cast<uint32_t>(127 - 14 - shift);
            bits = sign | (e << 23) | (mant << 13);
        }
    } else if (exp == 0x1Fu) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        const uint32_t e = exp + (127u - 15u);
        bits = sign | (e << 23) | (mant << 13);
    }

    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

uint16_t f32_to_f16_bits(float v)
{
    uint32_t bits = 0u;
    std::memcpy(&bits, &v, sizeof(bits));

    const uint16_t sign = static_cast<uint16_t>((bits >> 16) & 0x8000u);
    const uint32_t exp  = (bits >> 23) & 0xFFu;
    const uint32_t mant = bits & 0x007FFFFFu;

    if (exp == 0xFFu) {
        if (mant != 0u) {
            /* Preserve quiet NaN */
            return static_cast<uint16_t>(sign | 0x7E00u | ((mant >> 13) ? (mant >> 13) : 1u));
        }
        return static_cast<uint16_t>(sign | 0x7C00u);
    }

    const int32_t new_exp = static_cast<int32_t>(exp) - 127 + 15;
    if (new_exp >= 31) {
        return static_cast<uint16_t>(sign | 0x7C00u);
    }
    if (new_exp < -10) return sign;
    // Retain all discarded bits until the tie decision, including when
    // the rounded subnormal carries into the smallest normal.
    const bool tiny = new_exp <= 0;
    const unsigned shift = tiny ? static_cast<unsigned>(14 - new_exp) : 13u;
    const uint32_t m = tiny ? (mant | 0x00800000u) : mant;
    const uint32_t halfway = 1u << (shift-1);
    const uint32_t remainder = m & (2u*halfway-1u);
    uint32_t result = (tiny ? 0u : static_cast<uint32_t>(new_exp) << 10) + (m >> shift);
    if (remainder > halfway || (remainder == halfway && (result & 1u))) ++result;
    return static_cast<uint16_t>(sign | result);
}

static bool resolve_layout(const TensorCompareSpec &sp, size_t buf_size,
                           size_t *out_rows, size_t *out_width,
                           size_t *out_esz, size_t *out_stride,
                           std::string *out_err)
{
    if (sp.elements == 0u) {
        if (out_err) *out_err = "empty tensor spec";
        return false;
    }
    const size_t esz = sp.is_f32 ? 4u : 2u;
    const bool has_shape = (sp.logical_rows != 0u) || (sp.logical_w != 0u);
    if (has_shape &&
        static_cast<uint64_t>(sp.logical_w) * static_cast<uint64_t>(sp.logical_rows) != sp.elements) {
        if (out_err) *out_err = "invalid logical dimensions";
        return false;
    }
    const size_t rows      = has_shape ? sp.logical_rows : 1u;
    const size_t width     = has_shape ? sp.logical_w : sp.elements;
    if (width == 0u || width > std::numeric_limits<size_t>::max() / esz) {
        if (out_err) *out_err = "row_bytes overflow";
        return false;
    }
    const size_t row_bytes = width * esz;
    const size_t stride    = sp.row_stride_bytes ? sp.row_stride_bytes : row_bytes;

    if (stride < row_bytes || (stride % esz) != 0u) {
        if (out_err) *out_err = "invalid row_stride_bytes";
        return false;
    }
    if (rows > 1u && stride > (std::numeric_limits<size_t>::max() - row_bytes) / (rows - 1u)) {
        if (out_err) *out_err = "surface size overflow";
        return false;
    }
    const size_t min_bytes = (rows - 1u) * stride + row_bytes;
    if (buf_size < min_bytes) {
        if (out_err) {
            *out_err = "truncated surface got=" + std::to_string(buf_size) +
                       " need=" + std::to_string(min_bytes);
        }
        return false;
    }

    *out_rows   = rows;
    *out_width  = width;
    *out_esz    = esz;
    *out_stride = stride;
    return true;
}

bool outputs_all_finite(
    const std::vector<std::vector<uint8_t>> &raw,
    const std::vector<TensorCompareSpec> &specs,
    size_t *out_bad_tensor,
    size_t *out_bad_elem)
{
    if (raw.size() != specs.size() || specs.empty()) {
        if (out_bad_tensor) *out_bad_tensor = 0u;
        if (out_bad_elem) *out_bad_elem = 0u;
        return false;
    }

    for (size_t j = 0u; j < specs.size(); ++j) {
        size_t rows = 0u, width = 0u, esz = 0u, stride = 0u;
        if (!resolve_layout(specs[j], raw[j].size(), &rows, &width, &esz, &stride, nullptr)) {
            if (out_bad_tensor) *out_bad_tensor = j;
            if (out_bad_elem) *out_bad_elem = 0u;
            return false;
        }
        for (size_t r = 0u; r < rows; ++r) {
            const size_t start = r * stride;
            for (size_t c = 0u; c < width; ++c) {
                const size_t offset = start + c * esz;
                float val = 0.0f;
                if (specs[j].is_f32) {
                    std::memcpy(&val, raw[j].data() + offset, sizeof(val));
                } else {
                    uint16_t h = 0u;
                    std::memcpy(&h, raw[j].data() + offset, sizeof(h));
                    val = f16_bits_to_f32(h);
                }
                if (!std::isfinite(val)) {
                    if (out_bad_tensor) *out_bad_tensor = j;
                    if (out_bad_elem) *out_bad_elem = r * width + c;
                    return false;
                }
            }
        }
    }
    return true;
}

CompareResult compare_tensors(
    const std::vector<std::vector<uint8_t>> &npu_raw,
    const std::vector<std::vector<uint8_t>> &cpu_raw,
    const std::vector<TensorCompareSpec> &specs,
    const DualCheckThresholds &thresholds)
{
    CompareResult res;
    if (npu_raw.size() != cpu_raw.size() || npu_raw.size() != specs.size() || specs.empty()) {
        res.ok         = false;
        res.min_cosine = 0.0;
        res.note       = "output count mismatch";
        return res;
    }

    for (size_t j = 0u; j < specs.size(); ++j) {
        const auto &sp = specs[j];
        const auto &nr = npu_raw[j];
        const auto &cr = cpu_raw[j];

        if (nr.size() != cr.size()) {
            res.ok           = false;
            res.min_cosine   = 0.0;
            res.worst_tensor = j;
            res.note         = "output byte size mismatch out=" + std::to_string(j);
            return res;
        }

        size_t rows = 0u, width = 0u, esz = 0u, stride = 0u;
        std::string layout_err;
        if (!resolve_layout(sp, cr.size(), &rows, &width, &esz, &stride, &layout_err)) {
            res.ok           = false;
            res.min_cosine   = 0.0;
            res.worst_tensor = j;
            res.note         = layout_err + " out=" + std::to_string(j);
            return res;
        }

        double dot = 0.0;
        double na = 0.0;
        double nb = 0.0;
        double err2 = 0.0;
        double max_abs = 0.0;
        double max_rel = 0.0;
        size_t worst_i = 0u;

        for (size_t r = 0u; r < rows; ++r) {
            const size_t start = r * stride;
            for (size_t c = 0u; c < width; ++c) {
                const size_t idx    = r * width + c;
                const size_t offset = start + c * esz;
                double a = 0.0;
                double b = 0.0;
                if (sp.is_f32) {
                    float fa = 0.0f, fb = 0.0f;
                    std::memcpy(&fa, nr.data() + offset, sizeof(fa));
                    std::memcpy(&fb, cr.data() + offset, sizeof(fb));
                    a = static_cast<double>(fa);
                    b = static_cast<double>(fb);
                } else {
                    uint16_t ha = 0u, hb = 0u;
                    std::memcpy(&ha, nr.data() + offset, sizeof(ha));
                    std::memcpy(&hb, cr.data() + offset, sizeof(hb));
                    a = static_cast<double>(f16_bits_to_f32(ha));
                    b = static_cast<double>(f16_bits_to_f32(hb));
                }

                if (!std::isfinite(a) || !std::isfinite(b)) {
                    res.ok             = false;
                    res.has_non_finite = true;
                    res.min_cosine     = 0.0;
                    res.worst_tensor   = j;
                    res.worst_elem     = idx;
                    res.note           = "non-finite value out=" + std::to_string(j) +
                                         " idx=" + std::to_string(idx);
                    return res;
                }

                dot += a * b;
                na  += a * a;
                nb  += b * b;

                const double diff = std::fabs(a - b);
                err2 += diff * diff;
                if (diff > max_abs) {
                    max_abs = diff;
                    worst_i = idx;
                }

                const double denom = std::max(std::fabs(b), thresholds.rel_denom_floor);
                const double rel   = diff / denom;
                if (rel > max_rel) {
                    max_rel = rel;
                }
            }
        }

        const double norm_a = std::sqrt(na);
        const double norm_b = std::sqrt(nb);
        const double norm_ratio = (norm_b > 1e-12)
                                      ? (norm_a / norm_b)
                                      : ((norm_a <= thresholds.zero_ref_abs_tol) ? 1.0 : 999.0);
        const double rel_l2 = (norm_b > 1e-12) ? (std::sqrt(err2) / norm_b) : max_abs;
        const double cos_v  = (na < 1e-12 && nb < 1e-12)
                                  ? ((max_abs <= thresholds.zero_ref_abs_tol) ? 1.0 : 0.0)
                                  : (dot / (norm_a * norm_b + 1e-18));

        if (cos_v < res.min_cosine) {
            res.min_cosine   = cos_v;
            res.worst_tensor = j;
            res.worst_elem   = worst_i;
        }
        if (max_abs > res.worst_max_abs) res.worst_max_abs = max_abs;
        if (max_rel > res.worst_max_rel) res.worst_max_rel = max_rel;
        if (rel_l2 > res.worst_rel_l2)   res.worst_rel_l2  = rel_l2;
        if (std::fabs(norm_ratio - 1.0) > std::fabs(res.worst_norm_ratio - 1.0)) {
            res.worst_norm_ratio = norm_ratio;
        }

        bool pass = false;
        if (na < 1e-12 && nb < 1e-12) {
            pass = (max_abs <= thresholds.zero_ref_abs_tol);
        } else {
            const bool abs_or_rel_ok =
                (max_abs <= thresholds.max_abs_tol) &&
                (max_rel <= thresholds.max_rel_tol || rel_l2 <= thresholds.max_rel_tol);
            const bool cos_ok   = (cos_v >= thresholds.min_cosine);
            const bool scale_ok = (norm_ratio >= thresholds.min_norm_ratio &&
                                   norm_ratio <= thresholds.max_norm_ratio);
            pass = abs_or_rel_ok && cos_ok && scale_ok;
        }

        if (!pass) {
            char buf[256];
            std::snprintf(
                buf, sizeof(buf),
                "mismatch out=%zu idx=%zu cos=%.6f max_abs=%.6f max_rel=%.6f rel_l2=%.6f norm_ratio=%.4f",
                j, worst_i, cos_v, max_abs, max_rel, rel_l2, norm_ratio);
            res.ok   = false;
            res.note = buf;
            return res;
        }
    }

    res.ok   = true;
    res.note = "ok";
    return res;
}

/* =========================================================================
 * MuyuAneGate implementation
 * ========================================================================= */

static bool ensure_parent_dir(const std::string &path)
{
    const size_t slash = path.find_last_of('/');
    if (slash == std::string::npos || slash == 0u) return true;
    const std::string dir = path.substr(0u, slash);

    std::string cur;
    size_t pos = 0u;
    if (dir[0] == '/') {
        cur = "/";
        pos = 1u;
    }
    while (pos <= dir.size()) {
        const size_t next = dir.find('/', pos);
        const std::string part = (next == std::string::npos)
                                     ? dir.substr(pos)
                                     : dir.substr(pos, next - pos);
        if (!part.empty()) {
            if (!cur.empty() && cur.back() != '/') cur.push_back('/');
            cur += part;
            struct stat st;
            if (stat(cur.c_str(), &st) != 0) {
                if (mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) {
                    return false;
                }
            }
        }
        if (next == std::string::npos) break;
        pos = next + 1u;
    }
    return true;
}

std::string MuyuAneGate::sanitize_field(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\t' || c == '\n' || c == '\r') out.push_back(' ');
        else out.push_back(c);
    }
    if (out.size() > 160u) out.resize(160u);
    return out;
}

MuyuAneGate::MuyuAneGate(const Config &cfg) : cfg_(cfg)
{
    if (cfg_.status_tsv_path.empty()) {
        cfg_.status_tsv_path = kDefaultGateStatusPath;
    }
    if (cfg_.thresholds.required_probe_passes == 0u) {
        cfg_.thresholds.required_probe_passes = 1u;
    }
}

bool MuyuAneGate::load_unlocked()
{
    entries_.clear();
    loaded_ = true;

    FILE *fp = std::fopen(cfg_.status_tsv_path.c_str(), "r");
    if (!fp) {
        return true; /* non-existent TSV starts with empty cache */
    }

    char line[1024];
    while (std::fgets(line, sizeof(line), fp) != nullptr) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\0') continue;
        std::string s(line);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();

        std::vector<std::string> cols;
        size_t start = 0u;
        for (;;) {
            const size_t tab = s.find('\t', start);
            if (tab == std::string::npos) {
                cols.push_back(s.substr(start));
                break;
            }
            cols.push_back(s.substr(start, tab - start));
            start = tab + 1u;
        }
        if (cols.size() < 4u || cols[0].empty()) continue;

        GateEntry e;
        e.hash         = cols[0];
        e.state        = parse_gate_decision(cols[1]);
        e.pass_cnt     = static_cast<uint32_t>(std::strtoul(cols[2].c_str(), nullptr, 10));
        e.last_min_cos = std::strtod(cols[3].c_str(), nullptr);
        if (cols.size() >= 5u) e.last_max_abs = std::strtod(cols[4].c_str(), nullptr);
        if (cols.size() >= 6u) e.last_max_rel = std::strtod(cols[5].c_str(), nullptr);
        if (cols.size() >= 7u) e.runtime_fp   = cols[6];
        if (cols.size() >= 8u) e.note         = cols[7];

        entries_[e.hash] = std::move(e);
    }

    std::fclose(fp);
    return true;
}

bool MuyuAneGate::save_unlocked() const
{
    if (!ensure_parent_dir(cfg_.status_tsv_path)) {
        return false;
    }

    static std::atomic<uint64_t> s_tmp_seq{0u};
    const uint64_t seq = s_tmp_seq.fetch_add(1u, std::memory_order_relaxed) + 1u;
    const std::string tmp_path =
        cfg_.status_tsv_path + ".tmp." +
        std::to_string(static_cast<long>(getpid())) + "." +
        std::to_string(seq);
    FILE *fp = std::fopen(tmp_path.c_str(), "w");
    if (!fp) return false;

    std::fprintf(fp, "# hash\tstate\tpass_cnt\tmin_cos\tmax_abs\tmax_rel\truntime_fp\tnote\n");

    std::vector<std::string> keys;
    keys.reserve(entries_.size());
    for (const auto &kv : entries_) keys.push_back(kv.first);
    std::sort(keys.begin(), keys.end());

    for (const auto &k : keys) {
        const auto &e = entries_.at(k);
        std::fprintf(fp, "%s\t%s\t%u\t%.7f\t%.7f\t%.7f\t%s\t%s\n",
                     sanitize_field(e.hash).c_str(),
                     gate_decision_str(e.state),
                     e.pass_cnt,
                     e.last_min_cos,
                     e.last_max_abs,
                     e.last_max_rel,
                     sanitize_field(e.runtime_fp).c_str(),
                     sanitize_field(e.note).c_str());
    }

    const bool write_ok = (std::ferror(fp) == 0) && (std::fflush(fp) == 0);
    const bool close_ok = (std::fclose(fp) == 0);
    if (!write_ok || !close_ok) {
        (void)unlink(tmp_path.c_str());
        return false;
    }
    if (std::rename(tmp_path.c_str(), cfg_.status_tsv_path.c_str()) != 0) {
        (void)unlink(tmp_path.c_str());
        return false;
    }
    return true;
}

bool MuyuAneGate::reload()
{
    std::lock_guard<std::mutex> lk(mu_);
    return load_unlocked();
}

bool MuyuAneGate::save()
{
    std::lock_guard<std::mutex> lk(mu_);
    if (!loaded_) load_unlocked();
    return save_unlocked();
}

GateEntry MuyuAneGate::lookup(const std::string &model_hash)
{
    std::lock_guard<std::mutex> lk(mu_);
    if (!loaded_) load_unlocked();

    auto it = entries_.find(model_hash);
    if (it == entries_.end()) {
        GateEntry def;
        def.hash       = model_hash;
        def.state      = GateDecision::PROBING;
        def.runtime_fp = cfg_.runtime_fp;
        return def;
    }

    // A partial probing streak from an older runtime is stale too.
    if (it->second.runtime_fp != cfg_.runtime_fp) {
        it->second.state        = GateDecision::PROBING;
        it->second.pass_cnt     = 0u;
        it->second.last_min_cos = 0.0;
        it->second.last_max_abs = 0.0;
        it->second.last_max_rel = 0.0;
        it->second.note         = "invalidated due to runtime_fp change: " +
                                  it->second.runtime_fp + " -> " + cfg_.runtime_fp;
        it->second.runtime_fp   = cfg_.runtime_fp;
        (void)save_unlocked();
    }

    return it->second;
}

DualCheckOutcome MuyuAneGate::evaluate_dual_check(
    const std::string &model_hash,
    const std::vector<std::vector<uint8_t>> &npu_outputs,
    const std::vector<std::vector<uint8_t>> &cpu_outputs,
    const std::vector<TensorCompareSpec> &specs,
    int npu_exec_status,
    bool transient_npu_error)
{
    DualCheckOutcome out;
    // Bad reference data says nothing about NPU quality. Do not turn a
    // truncated, empty or nonfinite reference into a persisted demotion.
    if (!outputs_all_finite(cpu_outputs, specs, &out.compare.worst_tensor, &out.compare.worst_elem)) {
        out.status = -EINVAL;
        out.decision = lookup(model_hash).state;
        out.use_cpu_fallback = false;
        out.compare.note = "invalid CPU reference";
        return out;
    }
    std::lock_guard<std::mutex> lk(mu_);
    if (!loaded_) load_unlocked();

    GateEntry &entry = entries_[model_hash];
    if (entry.hash.empty() || entry.runtime_fp != cfg_.runtime_fp) {
        entry.hash         = model_hash;
        entry.state        = GateDecision::PROBING;
        entry.pass_cnt     = 0u;
        entry.last_min_cos = 0.0;
        entry.last_max_abs = 0.0;
        entry.last_max_rel = 0.0;
        entry.runtime_fp   = cfg_.runtime_fp;
    }

    if (npu_exec_status != 0) {
        out.compare.ok   = false;
        out.compare.note = "npu exec failed status=" + std::to_string(npu_exec_status);
        out.use_cpu_fallback = true;
        if (transient_npu_error) {
            /* Do NOT poison persistent gate status on transient DSP/npud outages */
            out.decision  = entry.state;
            out.persisted = false;
            return out;
        }
        entry.state        = GateDecision::DEMOTED_CPU;
        entry.pass_cnt     = 0u;
        entry.last_min_cos = 0.0;
        entry.note         = out.compare.note;
        out.decision       = GateDecision::DEMOTED_CPU;
        out.persisted      = save_unlocked();
        return out;
    }

    out.compare = compare_tensors(npu_outputs, cpu_outputs, specs, cfg_.thresholds);
    entry.last_min_cos = out.compare.min_cosine;
    entry.last_max_abs = out.compare.worst_max_abs;
    entry.last_max_rel = out.compare.worst_max_rel;
    entry.note         = out.compare.note;

    if (!out.compare.ok) {
        entry.state          = GateDecision::DEMOTED_CPU;
        entry.pass_cnt       = 0u;
        out.decision         = GateDecision::DEMOTED_CPU;
        out.use_cpu_fallback = true;
        out.persisted        = save_unlocked();
        return out;
    }

    entry.pass_cnt++;
    if (entry.pass_cnt >= cfg_.thresholds.required_probe_passes) {
        entry.state = GateDecision::PROMOTED_NPU;
    } else {
        entry.state = GateDecision::PROBING;
    }

    out.decision         = entry.state;
    out.use_cpu_fallback = false;
    out.persisted        = save_unlocked();
    return out;
}

ExecutionResult MuyuAneGate::execute_with_gate(
    const std::string &model_hash,
    const RunnerFn &npu_fn,
    const RunnerFn &cpu_ref_fn,
    const std::vector<TensorCompareSpec> &specs)
{
    ExecutionResult res;
    const GateEntry cur = lookup(model_hash);

    res.decision = cur.state;
    std::vector<std::vector<uint8_t>> npu_out, cpu_out;
    bool transient = false;
    int nrc = 0;
    if (cur.state != GateDecision::DEMOTED_CPU) {
        nrc = npu_fn ? npu_fn(npu_out, &transient) : -ENOSYS;
        if (cur.state == GateDecision::PROMOTED_NPU && !nrc && outputs_all_finite(npu_out, specs)) {
            res.used_npu = true;
            res.outputs = std::move(npu_out);
            return res;
        }
    }

    bool cpu_transient = false;
    res.status = cpu_ref_fn ? cpu_ref_fn(cpu_out, &cpu_transient) : -ENOSYS;
    if (res.status) {
        res.compare.note = "CPU reference failed status=" + std::to_string(res.status);
        return res;
    }
    if (cur.state == GateDecision::DEMOTED_CPU) {
        if (!outputs_all_finite(cpu_out, specs, &res.compare.worst_tensor, &res.compare.worst_elem)) {
            res.status = -EINVAL;
            res.compare.note = "invalid CPU fallback";
            return res;
        }
        res.cpu_fallback = true;
        res.outputs = std::move(cpu_out);
        return res;
    }

    const auto outcome = evaluate_dual_check(model_hash, npu_out, cpu_out, specs, nrc, transient);
    res.status = outcome.status;
    res.decision = outcome.decision;
    res.compare = outcome.compare;
    if (res.status) return res;
    res.cpu_fallback = outcome.use_cpu_fallback;
    res.used_npu = !outcome.use_cpu_fallback;
    res.outputs = res.cpu_fallback ? std::move(cpu_out) : std::move(npu_out);
    return res;
}

std::unordered_map<std::string, GateEntry> MuyuAneGate::snapshot()
{
    std::lock_guard<std::mutex> lk(mu_);
    if (!loaded_) load_unlocked();
    return entries_;
}

} // namespace muyu_ane
