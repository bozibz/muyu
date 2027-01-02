# SPDX-License-Identifier: BSD-2-Clause-Patent
# awk -v kind=graph -v want='18/1 1134/6 ...' -f check-execution.awk before after
# awk -v kind=cj -f check-execution.awk before after
# A pass is evidence for an isolated window, not proof of the caller's PID.
function reject(message) {
    failed = 1
    print "unconfirmed: " message > "/dev/stderr"
    exit 18
}
function counter(s) { return s ~ /^(0|[1-9][0-9]*)$/ && length(s) <= 15 }
BEGIN {
    if (kind == "graph" || kind == "dense3" || kind == "ordered" || kind == "compact") {
        expected = split(want, counts, " ")
        if (expected < 1 || expected > 16) reject("invalid projection count")
        for (i=1; i<=expected; i++) {
            if (counts[i] !~ /^[1-9][0-9]*\/[1-9][0-9]*$/) reject("invalid projection")
            needed[counts[i]]++
        }
    } else if (kind == "cj" || kind == "latin") {
        expected = 3
        order[1] = "image"
        order[2] = "orientation"
        order[3] = kind
    } else reject("unknown request type")
}
FNR == 1 {
    if (file && left) reject("truncated snapshot")
    if (++file > 2 || NF != 15 || $1 != "v1" || !counter($2) || !$2 ||
        length($3) != 16 || $3 !~ /^[a-f0-9]+$/) reject("invalid worker header")
    if (file == 1) worker = $2 ":" $3
    if (worker != $2 ":" $3) reject("worker restarted")
    for (i=4; i<=15; i++) {
        if (!counter($i) || $i+0 < prev[i]+0) reject("invalid or decreasing counter")
        delta[i] = $i-prev[i]
        prev[i] = $i
    }
    if (!$4 || $6+0 > $5+0 || $12+0 > $6+0 || $13+0 > $7+0) reject("inconsistent header")
    if (file == 1) start = $5+0
    left = $5 < 16 ? $5+0 : 16
    number = $5-left
    prior = 0
    next
}
{
    if (left-- <= 0 || NF != 13 || $1 != "r" || !counter($2) || $2+0 != ++number ||
        !counter($3) || $3+0 <= prior || $4 !~ /^(graph|dense3|ordered|compact|rejected|image|orientation|latin|cj|unknown)$/ ||
        length($12) != 8 || $12 !~ /^[0-9a-f]+$/ || !counter($13)) reject("malformed receipt")
    for (i=5; i<=11; i++) if (!counter($i)) reject("malformed detail")
    prior = $3+0
    if (file == 1) {
        saved[number] = $0
        latest = prior
        next
    }
    if (number <= start) {
        if (saved[number] != $0) reject("prior receipt changed")
        next
    }
    print $0
    if (prior <= latest || $6+0 >= 3 || !$13 || $13+0 >= prior) reject("stale program or sequence")
    if ($7 != 2 || !$8 || $8 != $9 || $9 != $10 || !$11 || $12 != "00000000")
        reject("missing write, cleanup, RPC or driver receipt")
    if (++seen > expected) reject("extra request")
    if (kind == "graph" || kind == "dense3" || kind == "ordered" || kind == "compact") {
        if ($4 != kind || $5 != 0 || --needed[$8 "/" $11] < 0) reject("unexpected projection")
        if (kind == "dense3" || kind == "ordered" || kind == "compact") {
            if (kind == "compact" && $8 != 48) reject("bad compact product count")
            if ($11 != 1 || $8 "/" $11 != counts[seen]) reject("dense3 order or RPC mismatch")
            if (seen == 1) binding = $6 ":" $13
            if (binding != $6 ":" $13) reject("dense3 program changed")
        }
    } else {
        if ($4 != order[seen] || $5 >= ($4=="cj" ? 61 : $4=="image" ? 1 : 22))
            reject("unexpected Vision stage or procedure")
    }
    products += $10
    rpcs += $11
}
END {
    if (failed) exit 18
    if (file != 2 || left || !delta[4] || seen != expected ||
        delta[5] != expected || delta[6] != expected) reject("incomplete or mixed execution")
    if (delta[7] != products || delta[8] != rpcs || !delta[9] ||
        delta[10] || delta[11] || delta[15]) reject("retries, rejected loads or totals disagree")
    if (delta[12] > expected || delta[13] > products) reject("unrelated FP32 work")
    printf "driver_receipts=%d products=%d RPCs=%d exits=%d loads=%d\n", seen, products, rpcs, delta[9], delta[14]
}
