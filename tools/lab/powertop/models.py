# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Data models, residency math, wake ranking, SM8635 energy model, and diff logic."""
from __future__ import annotations

from dataclasses import asdict, dataclass, field
from typing import Dict, Iterable, List, Mapping, Optional, Sequence, Tuple

# SM8635 (muyu) cluster layout matching boards/muyu & MuyuThermalGuard.h / SchedGovernor.h
CLUSTER_CORES: Dict[str, Tuple[int, ...]] = {
    "E": (0, 1, 2),       # A520 x3 (dom0)
    "P": (3, 4, 5, 6),    # A720 x4 (dom1)
    "X": (7,),            # Prime-X4 x1 (dom2)
}

CORE_TO_CLUSTER: Dict[int, str] = {
    cpu: name for name, cpus in CLUSTER_CORES.items() for cpu in cpus
}

# L_VAL tables from drivers/soc/thermal/tests/sched_governor_host.cpp (freq_mhz = lval * 19.2).
# Voltage points anchored to documented SM8635 VLUT knees in MuyuThermalGuard.h / SchedGovernor.h;
# intermediate OPPs are linearly interpolated (explicitly marked as estimated model parameters).
_DOM0_LVAL = (16, 22, 30, 38, 46, 54, 60, 65, 70, 77, 83, 89, 95, 100, 105)
_DOM1_LVAL = (20, 28, 36, 44, 52, 60, 66, 73, 78, 83, 89, 95, 101, 108, 115, 121, 128, 134, 140, 146)
_DOM2_LVAL = (32, 38, 44, 50, 56, 63, 69, 77, 86, 92, 101, 110, 120, 128, 136, 144, 151, 157)

# Known anchor points (freq_mhz, voltage_mv) per cluster from MuyuThermalGuard.h / SchedGovernor.h
_VOLTAGE_ANCHORS: Dict[str, Tuple[Tuple[float, float], ...]] = {
    "E": (
        (307.2, 580.0),
        (1344.0, 676.0),
        (1478.4, 704.0),
        (1593.6, 800.0),
        (2016.0, 920.0),
    ),
    "P": (
        (384.0, 580.0),
        (1593.6, 704.0),
        (2073.6, 800.0),
        (2188.8, 828.0),
        (2803.2, 1020.0),
    ),
    "X": (
        (614.4, 580.0),
        (1324.8, 660.0),
        (1651.2, 704.0),
        (1766.4, 724.0),
        (2304.0, 800.0),
        (3014.4, 1080.0),
    ),
}

# Effective dynamic switching capacitance coefficient (mW / (V^2 * GHz)) per core,
# placeholder calibrated estimates until validated against M1/CP1 live sweeps.
DEFAULT_CAP_COEFF_MW_PER_V2_GHZ: Dict[str, float] = {
    "E": 180.0,   # A520 efficiency core
    "P": 620.0,   # A720 performance core
    "X": 1350.0,  # Cortex-X4 prime core
}

# Per-core active static leakage estimate (mW) at nominal 0.70 V (placeholder estimate).
DEFAULT_LEAKAGE_MW: Dict[str, float] = {
    "E": 18.0,
    "P": 45.0,
    "X": 95.0,
}

IDLE_STATES: Tuple[str, ...] = ("wfi", "pc", "rail-pc", "l3-off")
DEEP_IDLE_STATES: Tuple[str, ...] = ("pc", "rail-pc", "l3-off")


@dataclass(frozen=True)
class OppPoint:
    """Single CPU Operating Performance Point."""
    cluster: str
    index: int
    lval: int
    freq_mhz: float
    voltage_mv: float
    estimated_voltage: bool = True


def _interp_voltage(cluster: str, freq_mhz: float) -> float:
    anchors = _VOLTAGE_ANCHORS[cluster]
    if freq_mhz <= anchors[0][0]:
        return anchors[0][1]
    if freq_mhz >= anchors[-1][0]:
        return anchors[-1][1]
    for (f0, v0), (f1, v1) in zip(anchors, anchors[1:]):
        if f0 <= freq_mhz <= f1:
            if f1 == f0:
                return v0
            t = (freq_mhz - f0) / (f1 - f0)
            return round(v0 + t * (v1 - v0), 1)
    return anchors[-1][1]


def build_sm8635_opp_tables() -> Dict[str, List[OppPoint]]:
    """Return estimated OPP tables for SM8635 E/P/X clusters."""
    tables: Dict[str, List[OppPoint]] = {}
    for cluster, lvals in (("E", _DOM0_LVAL), ("P", _DOM1_LVAL), ("X", _DOM2_LVAL)):
        anchor_freqs = {round(f, 1) for f, _ in _VOLTAGE_ANCHORS[cluster]}
        points: List[OppPoint] = []
        for idx, lval in enumerate(lvals):
            freq_mhz = round(lval * 19.2, 1)
            voltage_mv = _interp_voltage(cluster, freq_mhz)
            points.append(
                OppPoint(
                    cluster=cluster,
                    index=idx,
                    lval=lval,
                    freq_mhz=freq_mhz,
                    voltage_mv=voltage_mv,
                    estimated_voltage=(freq_mhz not in anchor_freqs),
                )
            )
        tables[cluster] = points
    return tables


SM8635_OPP_TABLES: Dict[str, List[OppPoint]] = build_sm8635_opp_tables()


def lookup_opp_voltage_mv(cluster: str, freq_mhz: float) -> float:
    """Return OPP voltage (mV) nearest to or interpolated from freq_mhz."""
    if cluster not in _VOLTAGE_ANCHORS:
        raise ValueError(f"unknown cluster: {cluster!r}")
    if freq_mhz <= 0:
        return _VOLTAGE_ANCHORS[cluster][0][1]
    return _interp_voltage(cluster, freq_mhz)


def core_power_mw(
    cluster: str,
    freq_mhz: float,
    cap_coeff: Optional[Mapping[str, float]] = None,
    leakage_mw: Optional[Mapping[str, float]] = None,
    include_leakage: bool = True,
) -> float:
    """Estimate active single-core power in mW: P = C_eff * V^2 * f + P_leak."""
    if cluster not in DEFAULT_CAP_COEFF_MW_PER_V2_GHZ:
        raise ValueError(f"unknown cluster: {cluster!r}")
    if freq_mhz <= 0:
        return 0.0
    v_volts = lookup_opp_voltage_mv(cluster, freq_mhz) / 1000.0
    f_ghz = freq_mhz / 1000.0
    coeff = (cap_coeff or DEFAULT_CAP_COEFF_MW_PER_V2_GHZ)[cluster]
    dyn_mw = coeff * (v_volts ** 2) * f_ghz
    leak = (leakage_mw or DEFAULT_LEAKAGE_MW)[cluster] if include_leakage else 0.0
    return dyn_mw + leak


@dataclass
class PowerSample:
    """Single point-in-time system power, thermal, display, and clock sample."""
    timestamp_s: float
    load_mw: Optional[float] = None
    battery_mw: Optional[float] = None
    system_power_in_mw: Optional[float] = None
    voltage_mv: Optional[float] = None
    current_ma: Optional[float] = None
    percent: Optional[int] = None
    ac: Optional[bool] = None
    soc_deci_c: Optional[int] = None
    cpu_deci_c: Optional[int] = None
    gpu_deci_c: Optional[int] = None
    battery_deci_c: Optional[int] = None
    pmic_deci_c: Optional[int] = None
    brightness_nits: Optional[float] = None
    brightness_level: Optional[float] = None
    refresh_hz: Optional[float] = None
    live_mhz: Dict[str, int] = field(default_factory=dict)
    request_mhz: Dict[str, int] = field(default_factory=dict)
    busy_pct: Dict[str, int] = field(default_factory=dict)
    profile: Optional[str] = None
    source_notes: List[str] = field(default_factory=list)

    def to_dict(self) -> Dict[str, object]:
        return asdict(self)


@dataclass
class CpuIdleState:
    """Counters for one idle state on one CPU core."""
    name: str
    entries: int = 0
    ticks: int = 0
    residency_ns: int = 0
    rejected: int = 0
    denied: int = 0
    legacy_residency_pct: Optional[float] = None


@dataclass
class CpuCoreIdle:
    """Per-core idle counters from machdep.piano_cpuidle_raw (or legacy fallback)."""
    cpu: int
    ready: bool = True
    states: Dict[str, CpuIdleState] = field(default_factory=dict)
    short_wfi: int = 0
    timer_cnt: int = 0
    ipi_cnt: int = 0
    reset_resumes: int = 0
    inflight_ns: int = 0
    denied_total: int = 0
    rejected_total: int = 0


@dataclass
class CpuIdleSnapshot:
    """Full-SoC cpuidle counter snapshot."""
    freq_hz: int = 0
    now_ticks: int = 0
    now_ns: int = 0
    level: int = 0
    max_level: int = 0
    mode: str = "unknown"
    cores: Dict[int, CpuCoreIdle] = field(default_factory=dict)
    is_raw: bool = True


@dataclass(frozen=True)
class ResidencyRow:
    """Computed delta residency ratio for one CPU core over a window."""
    cpu: int
    cluster: str
    window_ns: int
    state_pct: Dict[str, float]
    state_entries_delta: Dict[str, int]
    state_ns_delta: Dict[str, int]
    idle_pct: float
    deep_idle_pct: float
    active_pct: float
    short_wfi_delta: int
    timer_delta: int
    ipi_delta: int
    denied_delta: int
    rejected_delta: int
    reset_resumes_delta: int


@dataclass
class ResidencyDelta:
    """Per-core and per-cluster residency ratios computed from two snapshots."""
    window_s: float
    window_ns: int
    rows: List[ResidencyRow]
    cluster_pct: Dict[str, Dict[str, float]]
    mean_idle_pct: float
    mean_deep_idle_pct: float
    mean_active_pct: float
    note: str = ""

    def to_dict(self) -> Dict[str, object]:
        return asdict(self)


def compute_residency_delta(
    before: CpuIdleSnapshot,
    after: CpuIdleSnapshot,
) -> ResidencyDelta:
    """Compute exact per-core and cluster residency ratios from two raw snapshots."""
    if not after.is_raw or not before.is_raw:
        # Legacy fallback: emit boot-time cumulative percentages directly (zero delta math).
        rows: List[ResidencyRow] = []
        for cpu in sorted(after.cores):
            core = after.cores[cpu]
            if not core.ready:
                continue
            state_pct = {
                st_name: round(max(0.0, min(100.0, st.legacy_residency_pct or 0.0)), 2)
                for st_name, st in core.states.items()
            }
            idle_pct = min(100.0, sum(state_pct.values()))
            deep_pct = min(100.0, sum(state_pct.get(s, 0.0) for s in DEEP_IDLE_STATES))
            rows.append(
                ResidencyRow(
                    cpu=cpu,
                    cluster=CORE_TO_CLUSTER.get(cpu, "?"),
                    window_ns=0,
                    state_pct=state_pct,
                    state_entries_delta={k: v.entries for k, v in core.states.items()},
                    state_ns_delta={k: 0 for k in core.states},
                    idle_pct=round(idle_pct, 2),
                    deep_idle_pct=round(deep_pct, 2),
                    active_pct=round(max(0.0, 100.0 - idle_pct), 2),
                    short_wfi_delta=0,
                    timer_delta=0,
                    ipi_delta=0,
                    denied_delta=core.denied_total,
                    rejected_delta=core.rejected_total,
                    reset_resumes_delta=core.reset_resumes,
                )
            )
        return _summarize_residency(0, rows, note="legacy boot-cumulative fallback (machdep.piano_cpuidle)")

    window_ns = after.now_ns - before.now_ns
    if window_ns <= 0:
        return ResidencyDelta(
            window_s=0.0,
            window_ns=0,
            rows=[],
            cluster_pct={},
            mean_idle_pct=0.0,
            mean_deep_idle_pct=0.0,
            mean_active_pct=0.0,
            note="non-positive window (counter reset or identical snapshots)",
        )

    rows = []
    for cpu in sorted(after.cores):
        c_after = after.cores[cpu]
        c_before = before.cores.get(cpu)
        if not c_after.ready or c_before is None or not c_before.ready:
            continue

        state_pct: Dict[str, float] = {}
        state_entries_delta: Dict[str, int] = {}
        state_ns_delta: Dict[str, int] = {}
        denied_delta = 0
        rejected_delta = 0

        for st_name, st_a in c_after.states.items():
            st_b = c_before.states.get(st_name)
            b_entries = st_b.entries if st_b else 0
            b_ns = st_b.residency_ns if st_b else 0
            b_den = st_b.denied if st_b else 0
            b_rej = st_b.rejected if st_b else 0

            d_entries = max(0, st_a.entries - b_entries)
            d_ns = max(0, st_a.residency_ns - b_ns)
            # Clamp individual state delta to window_ns in case a long sleep completed mid-window
            d_ns_clamped = min(d_ns, window_ns)
            pct = (d_ns_clamped / window_ns) * 100.0

            state_entries_delta[st_name] = d_entries
            state_ns_delta[st_name] = d_ns_clamped
            state_pct[st_name] = round(pct, 2)
            denied_delta += max(0, st_a.denied - b_den)
            rejected_delta += max(0, st_a.rejected - b_rej)

        total_idle_ns = min(window_ns, sum(state_ns_delta.values()))
        idle_pct = (total_idle_ns / window_ns) * 100.0
        deep_ns = min(window_ns, sum(state_ns_delta.get(s, 0) for s in DEEP_IDLE_STATES))
        deep_pct = (deep_ns / window_ns) * 100.0
        active_pct = max(0.0, 100.0 - idle_pct)

        rows.append(
            ResidencyRow(
                cpu=cpu,
                cluster=CORE_TO_CLUSTER.get(cpu, "?"),
                window_ns=window_ns,
                state_pct=state_pct,
                state_entries_delta=state_entries_delta,
                state_ns_delta=state_ns_delta,
                idle_pct=round(idle_pct, 2),
                deep_idle_pct=round(deep_pct, 2),
                active_pct=round(active_pct, 2),
                short_wfi_delta=max(0, c_after.short_wfi - c_before.short_wfi),
                timer_delta=max(0, c_after.timer_cnt - c_before.timer_cnt),
                ipi_delta=max(0, c_after.ipi_cnt - c_before.ipi_cnt),
                denied_delta=denied_delta,
                rejected_delta=rejected_delta,
                reset_resumes_delta=max(0, c_after.reset_resumes - c_before.reset_resumes),
            )
        )

    return _summarize_residency(window_ns, rows)


def _summarize_residency(window_ns: int, rows: List[ResidencyRow], note: str = "") -> ResidencyDelta:
    cluster_pct: Dict[str, Dict[str, float]] = {}
    for cluster in ("E", "P", "X"):
        c_rows = [r for r in rows if r.cluster == cluster]
        if not c_rows:
            continue
        all_states = sorted({s for r in c_rows for s in r.state_pct})
        summary = {
            s: round(sum(r.state_pct.get(s, 0.0) for r in c_rows) / len(c_rows), 2)
            for s in all_states
        }
        summary["idle"] = round(sum(r.idle_pct for r in c_rows) / len(c_rows), 2)
        summary["deep_idle"] = round(sum(r.deep_idle_pct for r in c_rows) / len(c_rows), 2)
        summary["active"] = round(sum(r.active_pct for r in c_rows) / len(c_rows), 2)
        cluster_pct[cluster] = summary

    mean_idle = round(sum(r.idle_pct for r in rows) / len(rows), 2) if rows else 0.0
    mean_deep = round(sum(r.deep_idle_pct for r in rows) / len(rows), 2) if rows else 0.0
    mean_active = round(sum(r.active_pct for r in rows) / len(rows), 2) if rows else 0.0
    return ResidencyDelta(
        window_s=round(window_ns / 1e9, 4),
        window_ns=window_ns,
        rows=rows,
        cluster_pct=cluster_pct,
        mean_idle_pct=mean_idle,
        mean_deep_idle_pct=mean_deep,
        mean_active_pct=mean_active,
        note=note,
    )


@dataclass(frozen=True)
class WakeSource:
    """Single wake source (kext, irq, sigp, timer, or process) with rate."""
    kind: str
    name: str
    count: int
    rate_per_s: float
    detail: str = ""

    def to_dict(self) -> Dict[str, object]:
        return asdict(self)


def rank_wake_sources(
    before_counts: Mapping[Tuple[str, str], int],
    after_counts: Mapping[Tuple[str, str], int],
    window_s: float,
    details: Optional[Mapping[Tuple[str, str], str]] = None,
    limit: Optional[int] = None,
) -> List[WakeSource]:
    """Compute per-source wake deltas and rank descending by wakes/sec."""
    if window_s <= 0:
        return []
    ranked: List[WakeSource] = []
    for key, after_val in after_counts.items():
        before_val = before_counts.get(key, 0)
        delta = max(0, after_val - before_val)
        if delta == 0:
            continue
        kind, name = key
        ranked.append(
            WakeSource(
                kind=kind,
                name=name,
                count=delta,
                rate_per_s=round(delta / window_s, 2),
                detail=(details or {}).get(key, ""),
            )
        )
    ranked.sort(key=lambda w: (-w.rate_per_s, -w.count, w.kind, w.name))
    return ranked[:limit] if limit is not None else ranked


@dataclass(frozen=True)
class ProcessSample:
    """Per-process CPU time and idle-wake counters."""
    pid: int
    name: str
    cpu_time_s: float
    cpu_pct: float = 0.0
    idle_wakes: Optional[int] = None
    csw: Optional[int] = None
    cluster_hint: Optional[str] = None


@dataclass(frozen=True)
class EnergyEstimate:
    """Estimated energy attribution for one process over a sampling window."""
    pid: int
    name: str
    delta_cpu_s: float
    est_energy_mj: float
    est_power_mw: float
    assumed_cluster: str
    assumed_mhz: float
    assumed_voltage_mv: float
    idle_wakes_per_s: Optional[float] = None
    estimated: bool = True

    def to_dict(self) -> Dict[str, object]:
        return asdict(self)


def estimate_cluster_power_mw(
    residency: ResidencyDelta,
    live_mhz: Mapping[str, int],
    cap_coeff: Optional[Mapping[str, float]] = None,
    leakage_mw: Optional[Mapping[str, float]] = None,
) -> Dict[str, float]:
    """Estimate active CPU power per cluster (mW) from residency and live OPP frequencies."""
    out: Dict[str, float] = {}
    total = 0.0
    for cluster, cpus in CLUSTER_CORES.items():
        freq_mhz = float(live_mhz.get(cluster, 0))
        if freq_mhz <= 0:
            out[cluster] = 0.0
            continue
        p_single = core_power_mw(cluster, freq_mhz, cap_coeff=cap_coeff, leakage_mw=leakage_mw)
        active_sum = sum(r.active_pct / 100.0 for r in residency.rows if r.cluster == cluster)
        if not residency.rows:
            active_sum = 0.0
        p_cluster = p_single * active_sum
        out[cluster] = round(p_cluster, 1)
        total += p_cluster
    out["total"] = round(total, 1)
    return out


def _weighted_cluster_power(
    live_mhz: Mapping[str, int],
    cluster_weights: Optional[Mapping[str, float]] = None,
    cap_coeff: Optional[Mapping[str, float]] = None,
    leakage_mw: Optional[Mapping[str, float]] = None,
) -> Tuple[float, str, float, float]:
    """Return (weighted_power_mw, dominant_cluster, freq_mhz, voltage_mv)."""
    default_weights = {"E": 0.55, "P": 0.35, "X": 0.10}
    raw_weights = dict(cluster_weights) if cluster_weights else default_weights
    total_w = sum(max(0.0, v) for v in raw_weights.values())
    if total_w <= 0:
        raw_weights = default_weights
        total_w = sum(raw_weights.values())

    weighted_mw = 0.0
    dom_cluster = max(raw_weights, key=lambda c: raw_weights[c])
    for c, w in raw_weights.items():
        norm_w = max(0.0, w) / total_w
        f_mhz = float(live_mhz.get(c, 0)) or _VOLTAGE_ANCHORS[c][1][0]
        weighted_mw += norm_w * core_power_mw(c, f_mhz, cap_coeff=cap_coeff, leakage_mw=leakage_mw)
    dom_mhz = float(live_mhz.get(dom_cluster, 0)) or _VOLTAGE_ANCHORS[dom_cluster][1][0]
    dom_mv = lookup_opp_voltage_mv(dom_cluster, dom_mhz)
    return weighted_mw, dom_cluster, dom_mhz, dom_mv


def estimate_process_energy(
    before: Sequence[ProcessSample],
    after: Sequence[ProcessSample],
    window_s: float,
    live_mhz: Mapping[str, int],
    residency: Optional[ResidencyDelta] = None,
    cap_coeff: Optional[Mapping[str, float]] = None,
    leakage_mw: Optional[Mapping[str, float]] = None,
    limit: Optional[int] = None,
) -> List[EnergyEstimate]:
    """Estimate per-process CPU energy (mJ) and average power (mW) over window_s.

    When per-process cluster attribution is unavailable, uses active cluster
    residency weights from `residency` (falling back to E=0.55, P=0.35, X=0.10).
    """
    if window_s <= 0:
        return []

    before_map = {p.pid: p for p in before}

    # Build cluster weights from active residency when available
    cluster_weights: Optional[Dict[str, float]] = None
    if residency and residency.rows:
        active_by_cluster: Dict[str, float] = {}
        for cluster in ("E", "P", "X"):
            active_by_cluster[cluster] = sum(
                r.active_pct for r in residency.rows if r.cluster == cluster
            )
        if sum(active_by_cluster.values()) > 0:
            cluster_weights = active_by_cluster

    estimates: List[EnergyEstimate] = []
    for p_after in after:
        p_before = before_map.get(p_after.pid)
        b_time = p_before.cpu_time_s if p_before else 0.0
        d_cpu = max(0.0, p_after.cpu_time_s - b_time)
        # Fallback if ps cumulative time didn't move due to 10ms quantization
        if d_cpu == 0.0 and p_after.cpu_pct > 0.0:
            d_cpu = (p_after.cpu_pct / 100.0) * window_s

        d_idlew_rate: Optional[float] = None
        if p_after.idle_wakes is not None:
            b_iw = p_before.idle_wakes if (p_before and p_before.idle_wakes is not None) else 0
            d_iw = max(0, p_after.idle_wakes - b_iw)
            d_idlew_rate = round(d_iw / window_s, 2)

        if d_cpu <= 0.0 and (d_idlew_rate is None or d_idlew_rate <= 0.0):
            continue

        if p_after.cluster_hint in ("E", "P", "X"):
            c = p_after.cluster_hint
            f_mhz = float(live_mhz.get(c, 0)) or _VOLTAGE_ANCHORS[c][1][0]
            v_mv = lookup_opp_voltage_mv(c, f_mhz)
            p_mw = core_power_mw(c, f_mhz, cap_coeff=cap_coeff, leakage_mw=leakage_mw)
            dom_cluster, dom_mhz, dom_mv = c, f_mhz, v_mv
        else:
            p_mw, dom_cluster, dom_mhz, dom_mv = _weighted_cluster_power(
                live_mhz, cluster_weights=cluster_weights, cap_coeff=cap_coeff, leakage_mw=leakage_mw
            )

        energy_mj = p_mw * d_cpu
        avg_mw = energy_mj / window_s
        estimates.append(
            EnergyEstimate(
                pid=p_after.pid,
                name=p_after.name,
                delta_cpu_s=round(d_cpu, 4),
                est_energy_mj=round(energy_mj, 2),
                est_power_mw=round(avg_mw, 2),
                assumed_cluster=dom_cluster,
                assumed_mhz=round(dom_mhz, 1),
                assumed_voltage_mv=round(dom_mv, 1),
                idle_wakes_per_s=d_idlew_rate,
                estimated=True,
            )
        )

    estimates.sort(key=lambda e: (-e.est_energy_mj, -(e.idle_wakes_per_s or 0.0), e.pid))
    return estimates[:limit] if limit is not None else estimates


@dataclass
class DiffResult:
    """Differential measurement comparing baseline vs toggled subsystem state."""
    subsystem: str
    action: str
    baseline_load_mw: Optional[float]
    toggled_load_mw: Optional[float]
    delta_load_mw: Optional[float]
    baseline_battery_mw: Optional[float]
    toggled_battery_mw: Optional[float]
    delta_battery_mw: Optional[float]
    baseline_wake_per_s: float
    toggled_wake_per_s: float
    delta_wake_per_s: float
    baseline_deep_idle_pct: Optional[float] = None
    toggled_deep_idle_pct: Optional[float] = None
    delta_deep_idle_pct: Optional[float] = None
    wake_deltas: List[Dict[str, object]] = field(default_factory=list)
    samples_baseline: int = 0
    samples_toggled: int = 0
    notes: str = ""

    def to_dict(self) -> Dict[str, object]:
        return asdict(self)


def _mean_opt(values: Iterable[Optional[float]]) -> Optional[float]:
    clean = [v for v in values if v is not None]
    return round(sum(clean) / len(clean), 2) if clean else None


def compute_diff(
    subsystem: str,
    action: str,
    baseline_samples: Sequence[PowerSample],
    toggled_samples: Sequence[PowerSample],
    baseline_wakes: Sequence[WakeSource],
    toggled_wakes: Sequence[WakeSource],
    baseline_deep_idle_pct: Optional[float] = None,
    toggled_deep_idle_pct: Optional[float] = None,
    notes: str = "",
) -> DiffResult:
    """Compute delta mW, wake delta, and deep-idle delta (toggled - baseline)."""
    base_load = _mean_opt(s.load_mw for s in baseline_samples)
    tog_load = _mean_opt(s.load_mw for s in toggled_samples)
    d_load = round(tog_load - base_load, 2) if (base_load is not None and tog_load is not None) else None

    base_bat = _mean_opt(s.battery_mw for s in baseline_samples)
    tog_bat = _mean_opt(s.battery_mw for s in toggled_samples)
    d_bat = round(tog_bat - base_bat, 2) if (base_bat is not None and tog_bat is not None) else None

    base_wake_total = round(sum(w.rate_per_s for w in baseline_wakes), 2)
    tog_wake_total = round(sum(w.rate_per_s for w in toggled_wakes), 2)
    d_wake_total = round(tog_wake_total - base_wake_total, 2)

    base_map = {(w.kind, w.name): w.rate_per_s for w in baseline_wakes}
    tog_map = {(w.kind, w.name): w.rate_per_s for w in toggled_wakes}
    all_keys = sorted(set(base_map) | set(tog_map))
    wake_deltas = []
    for k in all_keys:
        b = base_map.get(k, 0.0)
        t = tog_map.get(k, 0.0)
        d = round(t - b, 2)
        if d != 0.0:
            wake_deltas.append({"kind": k[0], "name": k[1], "baseline_per_s": b, "toggled_per_s": t, "delta_per_s": d})
    wake_deltas.sort(key=lambda x: (-abs(float(x["delta_per_s"])), str(x["name"])))

    d_deep = (
        round(toggled_deep_idle_pct - baseline_deep_idle_pct, 2)
        if (baseline_deep_idle_pct is not None and toggled_deep_idle_pct is not None)
        else None
    )

    return DiffResult(
        subsystem=subsystem,
        action=action,
        baseline_load_mw=base_load,
        toggled_load_mw=tog_load,
        delta_load_mw=d_load,
        baseline_battery_mw=base_bat,
        toggled_battery_mw=tog_bat,
        delta_battery_mw=d_bat,
        baseline_wake_per_s=base_wake_total,
        toggled_wake_per_s=tog_wake_total,
        delta_wake_per_s=d_wake_total,
        baseline_deep_idle_pct=baseline_deep_idle_pct,
        toggled_deep_idle_pct=toggled_deep_idle_pct,
        delta_deep_idle_pct=d_deep,
        wake_deltas=wake_deltas,
        samples_baseline=len(baseline_samples),
        samples_toggled=len(toggled_samples),
        notes=notes,
    )
