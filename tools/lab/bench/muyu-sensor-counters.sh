#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Read-only aggregates. Never persist raw sysctl or IORegistry output.
set -eu
export LC_ALL=C
observe() {
    if "$@" 2>/dev/null; then printf '\n_ok\n'; fi
}
observe sysctl -n kern.unixnu_als_diag | awk '
    $0=="_ok" {ok=1}
    $1=="als:" {
        for (i=2; i<=NF; i++) if ($i~/^(rx|err|smp|tx|upd|sup|txe)=[0-9]+$/) {
            split($i, pair, "=")
            if (seen[pair[1]]++) bad=1
            lines[++n]="als_" $i
        }
    }
    END {if(ok && !bad)for(i=1;i<=n;i++)print lines[i]}'
for service in MuyuSensors MuyuAlsHidService ErhaiBacklight PianoDpu NativeGopDisplay; do
    observe ioreg -rc "$service" -d1 -w0 | awk -F'"' -v svc="$service" '
        function keep(k,v) {if(seen[k]++)bad=1;lines[++n]=k "=" v}
        $0=="_ok" {ok=1}
        svc=="MuyuSensors" && $2=="muyu-sensors-state" {keep("streaming",$4=="streaming")}
        svc=="PianoDpu" && $2=="muyu-display-phase" {keep("display_active",$4=="active")}
        svc=="ErhaiBacklight" && $2=="erhai-backlight-applied" && $3~/^ = (Yes|No)$/ {
            keep($2,$3==" = Yes")
        }
        $3~/^ = [0-9]+$/ {
            if ((svc=="MuyuSensors" && $2~/^muyu-sensors-(accel-rx|orient-seq)$/) ||
                (svc=="MuyuAlsHidService" && $2~/^(EventsDispatched|ColorEventsDispatched|EventAllocationErrors|CopyEventCount|CopyMatchingEventCount)$/) ||
                (svc=="ErhaiBacklight" && $2~/^erhai-backlight-(request|errors)$/) ||
                (svc=="PianoDpu" && $2=="piano-dpu-frame-stalls") ||
                (svc=="NativeGopDisplay" && $2~/^erhai-swap-brightness-(count|deferred|recovered|abandoned)$/))
                keep($2,substr($3,4))
        }
        END {if(ok && !bad)for(i=1;i<=n;i++)print lines[i]}'
done
