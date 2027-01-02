# `muyu-aned` service boundary

`muyu-aned` is the fail-closed service boundary for the future Core ML/MIL
adapter. It is deliberately separate from `muyu-npud`, which owns the CDSP
UserPD and FastRPC transport.

The current control protocol is a one-request-per-connection Unix socket
protocol at `/var/run/muyu-aned.sock`.

```text
PING\n    -> ANED/1 PONG ready=0|1
STATUS\n  -> ANED/1 STATUS ready=0|1 npud=0|1 boot=<state> flags=0x<flags>
CAPS\n    -> ANED/1 CAPS hmx=0|1 vtcm=<bytes> coherent=0|1
SELFTEST\n -> ANED/1 SELFTEST ok=0|1 rc=<errno> decision=PROBING|PROMOTED_NPU|DEMOTED_CPU used_npu=0|1 hmx_calls=<count>
```

The service returns `ready=0` when `muyu-npud` is absent, CDSP is disabled,
or the driver is not in `ready` state. It never claims ANE execution from a
capability probe alone. `SELFTEST` already runs a deterministic split-FP16
graph through `MuyuAneGate`, compares it with a CPU reference, and persists
the three-pass promotion state. General model ingestion, MIL lowering, and
buffer binding remain the next layer before exposing arbitrary evaluation.

The LaunchDaemon is `org.muyu.aned.plist`. It can be removed without touching
the stock Apple ANE service because the current endpoint is opt-in and does
not replace `com.apple.aned` yet.
