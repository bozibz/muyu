# SPDX-License-Identifier: BSD-2-Clause-Patent
# Six files in order: execution, observation and caps, before then after
# for each. The tag is computed outside the worker for the target process.
function reject(s,c) {
    invalid=1
    print "unconfirmed: " s > "/dev/stderr"
    exit c
}
function count(s) { return s ~ /^(0|[1-9][0-9]*)$/ && length(s)<=15 }
function digest(s,n) { return length(s)==n && s ~ /^[0-9a-f]+$/ && s !~ /^0+$/ }
function volume(n,p) {
    if (profile=="compact") return n>0 && p==48*n
    return n>0 && p>=320*n && p<=5120*n && (p-320*n)%960==0
}
BEGIN {
    if (framesWanted=="") framesWanted=1
    if (!count(framesWanted) || !framesWanted || framesWanted>768 ||
        (framesWanted>1 && (profile!="compact" || want!=48*framesWanted))) reject("invalid prediction count",18)
    if (!digest(tag,64) || !count(want)) reject("bad process tag or product count",18)
    if (profile!="ordered" && profile!="compact") reject("unknown arithmetic profile",18)
    marker=profile=="compact" ? "o2" : "o1"
}
FNR==1 {
    if (pending) reject("truncated snapshot",18)
    file++
    if (file<=2) {
        if (NF!=15 || $1!="v1" || !count($2) || !$2 || !digest($3,16)) reject("execution header",18)
        if (file==2 && ($2!=pid || ("e" $3)!=epoch)) reject("worker restarted",18)
        pid=$2
        epoch="e" $3
        for (i=4;i<=15;++i) {
            if (!count($i) || $i+0<value[1,i]+0) reject("regressed counter",18)
            value[file,i]=$i
            if (file==2) delta[i]=$i-value[1,i]
        }
        if (!$4 || $6+0>$5+0 || $12+0>$6+0 || $13+0>$7+0) reject("inconsistent totals",18)
        pending=$5<16?$5:16
        index0=$5-pending
        prior=0
        next
    }
    if (file<=4) {
        if (NF!=7 || $1!=marker || $2!=pid || ("e" $3)!=epoch || !count($4) || !count($5) ||
            $4!=value[file-2,4] || $5!=value[file-2,5] || !count($6) || (file==4 && $6!=lost) ||
            !count($7) || $7+0>8)
            reject("mismatched observation",18)
        lost=$6
        slots[file]=$7+0
        pending=$7+0
        next
    }
    if (file>6 || NF!=6) reject("caps fields",18)
    for (i=1;i<=6;++i) {
        if (!count($i) || $i+0<caps[i]+0) reject("invalid device counters",18)
        if (file==6) change[i]=$i-caps[i]
        caps[i]=$i
    }
    next
}
file<=2 {
    if (--pending<0 || NF!=13 || $1!="r" || !count($2) || $2+0!=++index0 || !count($3) ||
        $3+0<=prior || !count($13)) reject("invalid receipt sequence",18)
    prior=$3+0
    if (file==1) { previous[index0]=$0; last=prior; next }
    if (index0<=value[1,5]+0) {
        if ($0!=previous[index0]) reject("past receipt changed",18)
        next
    }
    for (i=5;i<=11;++i) if (!count($i)) reject("bad frame counter",18)
    if (prior<=last || $4!=profile || $5!=0 || $6+0>=3 || $7!=2 || !volume(1,$8) ||
        $8!=$9 || $8!=$10 || $11!=1 || $12!="00000000" || !$13 || $13+0>=prior)
        reject("no verified ordered write and Finish",18)
    if (!seen) binding=$6 "/" $13
    if (binding!=($6 "/" $13)) reject("binding changed",18)
    seen++
    visible+=$8
    next
}
file<=4 {
    if (--pending<0 || NF!=6 || $1!="o" || !digest($2,64)) reject("bad observation row",18)
    k="t" $2
    if (found[file,k]++) reject("duplicate observation",18)
    for (i=3;i<=6;++i) if (!count($i)) reject("bad observation counter",18)
    if ($4+0>$3+0 || !volume($3,$5) || !$6 || $3+0>value[file-2,6]+0 || $5+0>value[file-2,7]+0)
        reject("invalid observation totals",18)
    if (file==3 && (!oldest || $6+0<oldest)) { oldest=$6+0; retire=k }
    if (k!=("t" tag)) {
        if (file==3) elsewhere[k]=$0
        else if (elsewhere[k]!=$0) reject("other submitter or model",18)
        else delete elsewhere[k]
        next
    }
    for (i=3;i<=6;++i) {
        if ($i+0<target[i]+0) reject("observation counter regressed",18)
        if (file==4) observed[i]=$i-target[i]
        target[i]=$i
    }
    next
}
{ reject("extra device record",18) }
END {
    if (invalid) exit
    if (file!=6 || pending) reject("incomplete paired files",18)
    for (k in elsewhere)
        if (slots[3]!=8 || slots[4]!=8 || k!=retire || found[3,"t" tag] || !found[4,"t" tag])
            reject("missing prior submitter",18)
    if (!delta[5]) reject("no submitted frames",9)
    n=delta[6]
    if (!found[4,"t" tag] || !delta[4] || !n || n!=delta[5] || n!=observed[3] ||
        observed[4]>n || !observed[6] || target[6]!=prior || n!=delta[8] ||
        !volume(n,delta[7]) || observed[5]!=delta[7] || seen!=(n>16?16:n) ||
        (seen==n ? visible!=delta[7] : !volume(n-seen,delta[7]-visible)))
        reject("submitter, graph or work mismatch",18)
    exits=delta[9]
    if (!exits || exits>n || delta[10] || delta[11] || delta[12] || delta[13] || delta[15])
        reject("retry, rejection or unrelated activity",18)
    if (caps[1] || change[2]!=change[3]+change[4] || change[3]!=12*exits+n ||
        change[4]!=exits || change[5]!=3*exits || change[6]!=change[5])
        reject("unmatched transport counters",18)
    if (want && (n!=framesWanted || delta[7]!=want)) {
        if (framesWanted>1 && n<framesWanted)
            reject("partial coverage " n "/" framesWanted,18)
        reject("wrong control shape",18)
    }
    printf "matched_frames=%d callback_submits=%d products=%d RPCs=%d clean_exits=%d\n",n,observed[4],delta[7],n,exits
}
