# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Validated runtime sysctl search space for Xiaomi Pad 7 Pro (muyu)."""
from __future__ import annotations

from dataclasses import dataclass
from typing import Mapping


@dataclass(frozen=True)
class ParamSpec:
    name: str
    kind: str  # "int_range" or "choice"
    low: int | None = None
    high: int | None = None
    step: int = 1
    choices: tuple[int, ...] = ()
    description: str = ""

    def all_values(self) -> tuple[int, ...]:
        if self.kind == "choice":
            return self.choices
        assert self.low is not None and self.high is not None
        return tuple(range(self.low, self.high + 1, self.step))

    def validate(self, value: object) -> int:
        if isinstance(value, bool) or not isinstance(value, int):
            raise ValueError(f"{self.name}: expected int, got {value!r}")
        if self.kind == "choice":
            if value not in self.choices:
                raise ValueError(f"{self.name}: {value} not in allowed choices {self.choices}")
            return value
        assert self.low is not None and self.high is not None
        if value < self.low or value > self.high:
            raise ValueError(f"{self.name}: {value} outside [{self.low}, {self.high}]")
        if (value - self.low) % self.step != 0:
            raise ValueError(f"{self.name}: {value} not aligned to step {self.step} from {self.low}")
        return value


# Strictly whitelisted RW sysctls verified in drivers/soc/thermal/MuyuThermal.cpp
# and drivers/soc/gpu/macos/MuyuGpu.cpp.
SYSCTL_WHITELIST: tuple[ParamSpec, ...] = (
    ParamSpec(
        name="machdep.muyu_cpu_governor",
        kind="choice",
        choices=(0, 1),
        description="CPU governor mode (0=legacy polling, 1=sched_perfcontrol PELT)",
    ),
    ParamSpec(
        name="machdep.muyu_cpu_deadline_dvfs",
        kind="choice",
        choices=(0, 1),
        description="gov1 frame-deadline DVFS floor from work_interval_notify (0=off, 1=on)",
    ),
    ParamSpec(
        name="machdep.muyu_cpu_cap_perf",
        kind="int_range",
        low=50,
        high=95,
        step=5,
        description="dom1 (P-A720) LUT ceiling percentage override",
    ),
    ParamSpec(
        name="machdep.muyu_cpu_cap_prime",
        kind="int_range",
        low=50,
        high=95,
        step=5,
        description="dom2 (Prime-X4) LUT ceiling percentage override",
    ),
    ParamSpec(
        name="machdep.muyu_gpu_turbo_busy_pct",
        kind="int_range",
        low=40,
        high=90,
        step=5,
        description="GPU DCVS busy% threshold to enter L10/L11 turbo",
    ),
    ParamSpec(
        name="machdep.muyu_gpu_mailbox_backoff_max_ms",
        kind="choice",
        choices=(1, 2, 4, 8, 16),
        description="GPU mailbox idle backoff ceiling in ms",
    ),
)

WHITELIST_BY_NAME: dict[str, ParamSpec] = {p.name: p for p in SYSCTL_WHITELIST}


def validate_params(params: Mapping[str, object]) -> dict[str, int]:
    """Validate that params only touch whitelisted sysctls with legal values."""
    unknown = set(params) - set(WHITELIST_BY_NAME)
    if unknown:
        raise ValueError(f"non-whitelisted sysctl(s): {sorted(unknown)}")
    out: dict[str, int] = {}
    for name, val in params.items():
        out[name] = WHITELIST_BY_NAME[name].validate(val)
    return out
