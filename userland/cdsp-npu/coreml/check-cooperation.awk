# SPDX-License-Identifier: BSD-2-Clause-Patent
# Check one isolated 12-input run of the signed client. Timing policy is
# recomputed from raw paired durations, independently of the driver's vote.
function reject(reason, code) {
    invalid=1
    print "unconfirmed: " reason > "/dev/stderr"
    exit code
}
function parse(   j,k,p) {
    for (k in v) delete v[k]
    for (j=1; j<=NF; ++j) {
        if (split($j,p,"=")!=2 || !length(p[2]) || (p[1] in v)) reject("malformed field",18)
        v[p[1]]=p[2]
    }
}
function uint(s) { return s ~ /^(0|[1-9][0-9]*)$/ && length(s)<=12 }
function requireNumbers(fields,    f,i,n) {
    n=split(fields,f," ")
    for (i=1;i<=n;i++) if (!uint(v[f[i]])) reject("bad or absent " f[i],18)
}
function median(a,   i,j,s) {
    for (i=1;i<=8;++i) for (j=i+1;j<=8;++j) if (a[i]+0>a[j]+0) {
        s=a[i]; a[i]=a[j]; a[j]=s
    }
    return int((a[4]+a[5])/2)
}
BEGIN {
    if (mode!="adaptive" && mode!="metal" && mode!="route") reject("bad mode",18)
    control=mode=="metal"
}
/^metal_device=/ {
    if (++devices!=1 || $NF!="driver_extension=1") reject("wrong Metal driver",18)
    next
}
/^sample=/ {
    parse()
    requireNumbers("sample exact failed mismatched attempted memory_wrong")
    if (mode=="route") {
        if (++rows!=1 || v["sample"]!=0 || v["mode"]!="all") reject("unexpected route record",18)
        if (v["exact"]!=1) reject("wrong result",5)
        if (v["failed"]!=0 || v["mismatched"]!=0 || v["unequal"]!="0,0,0" ||
            v["memory_wrong"]!=0 || v["split"]!="0/0") reject("rejected projection",9)
        if (v["selected"]=="source" && v["original"] ~ /^[345]\/5$/ && v["attempted"]==1 &&
            v["memory"]=="0/0" && v["dense"]=="0/0") next
        if (v["original"] !~ /^[0-4]\/5$/) reject("invalid source plan",9)
        if (v["selected"]=="memory" && v["memory"] ~ /^[345]\/5$/ && v["dense"]=="0/0" && v["attempted"]==8) next
        if (v["selected"]=="dense" && v["dense"]=="3/3" && v["attempted"]==2 &&
            v["memory"] ~ /^[0-4]\/5$/) next
        reject("not a verified single dense chain",9)
    }
    if (pending || !uint(v["sample"]) || v["sample"]+0!=frames || v["mode"]!=mode ||
        v["exact"]!=1 || v["selected"]=="reference" || v["selected"]=="none") reject("client result",18)
    if (v["failed"]!=0 || v["mismatched"]!=0 || v["memory_wrong"]!=0 || v["unequal"]!="0,0,0")
        reject("precision or execution fallback",9)
    selected=v["selected"]
    attempted=v["attempted"]
    memory=v["memory"]
    dense=v["dense"]
    pending=1
    next
}
/^frame=/ {
    parse()
    requireNumbers("frame attempted mismatch failed timeout gpu_wrong neural_wrong pairs cycles neural_first next")
    ++frames
    if (!pending || !uint(v["frame"]) || v["frame"]+0!=frames || frames>12 ||
        selected!=v["selected"] || v["mismatch"]!=0 || v["failed"]!=0 || v["timeout"]!=0 ||
        v["gpu_wrong"]!=0 || v["neural_wrong"]!=0) reject("missing or rejected frame",18)
    pending=0
    if (!uint(v["gpu_ns"]) || !uint(v["neural_ns"]) ||
        !uint(v["median_gpu_ns"]) || !uint(v["median_neural_ns"])) reject("missing timing",18)
    g=v["gpu_ns"]+0
    n=v["neural_ns"]+0
    if (control) {
        if (selected!="gpu" || attempted!=0 || v["attempted"]!=1 || v["candidate"]!="none" ||
            !g || n || v["cycles"]!=0 || v["pairs"]!=0 || v["next"]!=3 ||
            v["candidate_plan"]!="0/0" || v["neural_first"] || v["median_gpu_ns"] || v["median_neural_ns"])
            reject("non-GPU control",18)
        next
    }
    if (frames==1) { provider=v["candidate"]; placement=v["candidate_plan"] }
    if (v["candidate"]!=provider || v["candidate_plan"]!=placement) reject("provider changed",18)
    if (provider=="memory" && memory==placement && placement ~ /^[345]\/5$/) bit=8
    else if (provider=="source" && placement ~ /^[345]\/5$/) bit=1
    else if (provider=="dense" && dense==placement && placement=="3/3") bit=2
    else reject("no eligible neural plan",9)
    if (frames<=9) {
        if (v["attempted"]!=3 || attempted!=bit || selected!="gpu" || !n || !g ||
            v["neural_first"]!=(frames>1 && frames%2==1) || v["pairs"]!=frames-1)
            reject("bad calibration",18)
        if (frames>1) {
            gpu[frames-1]=g
            neural[frames-1]=n
            wins+=(n<g)
        }
        if (frames<9 && (v["next"]!=1 || v["cycles"]!=0 || v["median_gpu_ns"] || v["median_neural_ns"]))
            reject("premature switch",18)
        if (frames==9) {
            gm=median(gpu)
            nm=median(neural)
            take=(nm*100<=gm*95 && wins>=6 && neural[8]*100<=gpu[8]*120)
        }
    } else if (take) {
        if (selected!=provider || attempted!=bit || v["attempted"]!=2 || g || !n ||
            n>2*gm || v["neural_first"]!=1) reject("neural path not used",9)
    } else if (selected!="gpu" || attempted!=0 || v["attempted"]!=1 || !g || n || v["neural_first"])
        reject("unexpected adoption",18)
    if (frames>=9 && (v["median_gpu_ns"]!=gm || v["median_neural_ns"]!=nm ||
        v["cycles"]!=1 || v["pairs"]!=8 || v["next"]!=(take ? 2 : 0))) reject("changed timing decision",18)
}
END {
    if (invalid) exit
    if (mode=="route") {
        if (rows!=1 || devices || frames) reject("unexpected route session",18)
        exit
    }
    if (devices!=1 || frames!=12 || pending) reject("incomplete run",18)
    print control ? 0 : (take ? 12 : 9)
}
