# SPDX-License-Identifier: BSD-2-Clause-Patent
# Arguments are two execution snapshots then two native-activity snapshots.
# These anonymous counters diagnose upstream decisions. A valid correlated
# observation and the device counters are still required by check-ordered.
function reject(reason) {
    bad=1
    print "native_path=unconfirmed " reason > "/dev/stderr"
    exit 18
}
function count(s) { return s ~ /^(0|[1-9][0-9]*)$/ && length(s)<=15 }
BEGIN { split("open create populate prepare map execute other",name," ") }
FNR==1 {
    if (++file<=2) {
        if ($1!="v1" || NF!=15 || !count($2) || !$2 || length($3)!=16 ||
            $3!~/^[0-9a-f]+$/ || $3~/^0+$/ || !count($4) || !$4 ||
            !count($5) || !count($6) || $6+0>$5+0) reject("bad execution header")
        if (file==2 && ($2!=pid || ("e" $3)!=epoch || $4+0<revision[1]+0 ||
            $5+0<frames[1]+0 || $6+0<accepted[1]+0)) reject("worker identity changed")
        pid=$2
        epoch="e" $3
        revision[file]=$4
        frames[file]=$5
        accepted[file]=$6
        next
    }
    if (file>4 || pending || NF!=6 || $1!="t1" || $2!=pid || ("e" $3)!=epoch ||
        !count($4) || !count($5) || !count($6) || !$6 || $4!=revision[file-2] ||
        $5!=frames[file-2] || (file==4 && $6!=generation)) reject("incoherent activity header")
    generation=$6
    pending=7
    next
}
file<=2 { next }
{
    k=$2
    if (!pending || k!=name[8-pending] || NF!=6 || $1!="s" ||
        !count($3) || !count($4) || !count($5) || $3!=$4 || $5+0>$3+0 ||
        length($6)!=8 || $6!~/^[0-9a-f]+$/ || (($6=="00000000")!=($5==0))) reject("malformed or busy stage")
    --pending
    if (file==3) {
        started[k]=$3
        failed[k]=$5
        code[k]=$6
    } else {
        delta[k]=$3-started[k]
        errors[k]=$5-failed[k]
        if (errors[k]<0 || errors[k]>delta[k] || (!errors[k] && ("s" $6)!=("s" code[k])))
            reject("stage regressed")
        total+=delta[k]
        failures+=errors[k]
        if (errors[k]) printf "native_failure stage=%s count=%d last=0x%s\n",k,errors[k],$6 > "/dev/stderr"
    }
}
END {
    if (bad) exit
    if (file!=4 || pending || (total && revision[1]==revision[2])) reject("incomplete or stale window")
    state=failures ? "driver_rejection" : delta["execute"] ? "execute" : \
          (delta["map"] || delta["prepare"]) ? "prepared_without_execute" : \
          (delta["create"] || delta["populate"]) ? "created_without_execute" : \
          total ? "contact_without_execute" : "no_native_calls"
    printf "native_path=%s",state
    for (i=1;i<=7;++i) printf " %s=%d",name[i],delta[name[i]]
    printf "\n"
    if (failures || delta["execute"]!=frames[2]-frames[1] ||
        delta["execute"]!=accepted[2]-accepted[1]) reject("rejected or unmatched native calls")
}
