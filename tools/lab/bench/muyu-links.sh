#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Passive Muyu link counters only. No pairing, scans, network requests,
# SSIDs, addresses, key events or audio data. Sample twice around a workload.
set -eu
export LC_ALL=C
num() {
    ioreg -rc "$1" -d1 -w0 | awk -v k="\"$2\"" '$1==k && $2=="=" && $3~/^[0-9]+$/{print $3;exit}'
}
flag() {
    ioreg -rc "$1" -d1 -w0 | awk -v k="\"$2\"" '
        $1==k && $2=="=" && ($3=="Yes" || $3=="No"){print ($3=="Yes"?1:0);exit}'
}
now=$(date -u +%s)
boot_info=$(sysctl -n kern.boottime)
start=$(printf '%s\n' "$boot_info" | sed -nE 's/.*sec = ([0-9]{10}),.*/\1/p')
boot_usec=$(printf '%s\n' "$boot_info" | sed -nE 's/.*usec = ([0-9]{1,6})[ ,}].*/\1/p')
printf 'seconds=%s\nboot=%s\n' "$now" "$start"
# Resolve the built-in station by owner, never by interface number. Only
# allow-listed counters leave awk. A transient NCM/STA name collision is
# not a usable sample, even if the default route happens to be wireless.
station_owner() {
    {
        if ioreg -lrc PianoWifi80211 -w0 2>/dev/null; then echo _station_ok; fi
        echo _ncm
        if ioreg -lrc PianoUsbNet -w0 2>/dev/null; then echo _ncm_ok; fi
    } | awk -F'"' '
        $0=="_station_ok" {wifiOk=1;next}
        $0=="_ncm" {usb=1;next}
        $0=="_ncm_ok" {usbOk=1;next}
        ($2=="BSD Name" || $2=="IOInterfaceName") && $4~/^en[0-9][0-9]?[0-9]?$/ {
            if(usb) ncm[$4]=1
            else if($2=="BSD Name"){dev=$4; n++}
            else aliasName[$4]=1
        }
        !usb && $2=="IOLinkStatus" {
            x=$3;sub(/^[[:space:]]*=[[:space:]]*/,"",x)
            if(x!~/^[0-9]+$/ || (status && flags!=x)) bad=1
            status=1;flags=x
        }
        !usb && $2=="muyu-wifi-transfer" {
            attr++
            if($4!~/^v=1 controller=[0-9]+ interface=[0-9]+ epoch=[0-9]+$/) bad=1
            split($4,meta," ")
        }
        END {
            for(key in aliasName)if(key!=dev)bad=1
            if(!wifiOk || !usbOk || !n) print "wifi=unavailable"
            else if(bad || n!=1 || attr>1 || ncm[dev]) print "wifi=ambiguous"
            else {
                print "wifi="dev
                print "flags="flags
                if(attr==1)for(i=1;i<=4;i++)print "wifi_"meta[i]
            }
        }'
}

station_ip() {
    # Classify local configuration inside this pipe. Never copy or print
    # interface addresses, the network identity, or any route.
    { if ifconfig "$1" 2>/dev/null; then echo _if_ok; fi; } | awk '
        function configured4(v, a,i) {
            if(split(v,a,/[.]/)!=4)return 0
            for(i=1;i<=4;i++) if(a[i]!~/^[0-9]+$/ || length(a[i])>3 || a[i]>255)return 0
            return a[1]>0 && a[1]<224 && a[1]!=127 && !(a[1]==169 && a[2]==254)
        }
        function configured6(v, a,i,n,units) {
            if(v!~/^([23][0-9a-f][0-9a-f][0-9a-f]|f[cd][0-9a-f][0-9a-f]):[0-9a-f:]+$/)return 0
            if(v~/:::|::.*::|[^:]:$/)return 0
            n=split(v,a,":")
            for(i=1;i<=n;i++) {
                if(length(a[i])>4)return 0
                if(a[i]!="")units++
            }
            return (v~/::/) ? units<8 : units==8
        }
        $0=="_if_ok" {ok=1}
        $1=="status:" {status++;up=($2=="active")}
        $1=="inet" && configured4($2) {v4=1}
        $1=="inet6" && configured6(tolower($2)) &&
            $0!~/[[:space:]](tentative|duplicated|detached|deprecated)([[:space:]]|$)/ {v6=1}
        END {if(ok && status==1)printf "active=%d\nipv4=%d\nipv6=%d\n",up,v4,v6}'
}

station_bytes() {
    { if netstat -I "$1" -b -n 2>/dev/null; then echo _stats_ok; fi; } | awk -v dev="$1" '
        $0=="_stats_ok" {ok=1;next}
        $1=="Name" {
            header++;width=NF
            for(i=1;i<=NF;i++){if(col[$i])bad=1;col[$i]=i}
            next
        }
        $1==dev && col["Network"] && $(col["Network"])~/^<Link#[0-9]+>$/ {
            rows++
            if(NF!=width)next
            id=$(col["Network"]); sub(/^<Link#/,"",id);sub(/>$/,"",id)
            split("Ipkts Opkts Ibytes Obytes Ierrs Oerrs",fields," ")
            for(i=1;i<=6;i++){
                c=col[fields[i]]
                if(!c || $c!~/^[0-9]+$/)bad=1
                else data[i]=$c
            }
        }
        END {
            if(ok && header==1 && rows==1 && id && !bad) {
                printf "wifi_index=%s\nrx_packets=%s\ntx_packets=%s\n",id,data[1],data[2]
                printf "rx_bytes=%s\ntx_bytes=%s\nrx_errors=%s\ntx_errors=%s\n",data[3],data[4],data[5],data[6]
            }
        }'
}

station_driver() {
    { if sysctl -n machdep.piano_wifi_datapath 2>/dev/null; then echo _driver_ok; fi; } | awk -v prefix="$1" '
        BEGIN {
            count=split("depth queued posted tx_drops queued_data pending_data rx_submitted rx_drops enobufs family_drops send_down send_size",keys," ")
            for(i=1;i<=count;i++)wanted[keys[i]]=1
        }
        $0=="_driver_ok" {ok=1;next}
        {for(i=1;i<=NF;i++){
            parts=split($i,pair,"=");k=pair[1]
            if(k in wanted) {
                if(parts!=2 || pair[2]!~/^[0-9]+$/ || seen[k]++)bad=1
                values[k]=pair[2];n++
            }
        }}
        END{if(ok && !bad && n==count)for(i=1;i<=count;i++)print prefix keys[i]"="values[keys[i]]}'
}

station_sample() {
    owner=$(station_owner)
    wifi=$(printf '%s\n' "$owner"|awk -F= '$1=="wifi"{print $2}')
    case "$wifi" in
        en[0-9]*)
            initial=$(station_ip "$wifi")
            before=$(station_driver wifi_)
            counters=$(station_bytes "$wifi")
            after=$(station_driver wifi_after_)
            final=$(station_ip "$wifi")
            if [ "$initial" != "$final" ] || [ "$owner" != "$(station_owner)" ]; then
                echo wifi=unstable
                return
            fi
            printf '%s\n' "$owner"
            printf 'wifi_boot_usec=%s\n' "$boot_usec"
            for block in "$initial" "$before" "$counters" "$after";do
                if [ -n "$block" ];then printf '%s\n' "$block";fi
            done
            printf 'wifi_until=%s\n' "$(date -u +%s)"
            ;;
        *) printf '%s\n' "$owner" ;;
    esac
}
station_sample
if [ "${1:-}" = --wifi-only ];then exit 0;fi
printf 'hci=%s\n' "$(flag IOBluetoothHCIController BluetoothTransportConnected)"
printf 'sco_dropped=%s\n' "$(num Sm8750Bluetooth sm8750-bt-h4-sco-dropped)"
# Only the current voice session can witness live duplex. Never infer a
# call from controller attachment, a historical session or A2DP activity.
ioreg -rc Sm8750Bluetooth -d1 -w0 | awk -F'"' '$2=="sm8750-bt-voice-media" {
    if ($4=="idle") {print "voice=idle";exit}
    split($4,fields," ")
    for(i in fields) if(fields[i]~/^(session|opened|live|epoch|dropped|failed|tx|rx|txBytes|rxBytes|cleanRxBytes|suspect|missing|partial|empty|oddPcm|invalidHeader|inconsistent)=[0-9]+$/)
        print "voice_"fields[i]
    exit
}'
printf 'pen_input=%s\n' "$(flag MuyuTouchHID MuyuPenWireEnabled)"
printf 'pen_active=%s\n' "$(flag MuyuTouchHID MuyuPenInUse)"
printf 'cover_attached=%s\n' "$(flag MuyuKeyboard muyu-keyboard-attached)"
ioreg -rc MuyuKeyboard -d1 -w0|awk -F'"' '$2=="muyu-keyboard-state" && $4~/^(active|detached|disabled|probing|recovering|pogo-fault|transport-fault|over-current|rom-awaiting-fw|sleeping|fw-upload-failed|runtime-parked|absent-parked)$/{ print "cover_state="$4;exit }'

# Only report counters. Do not open HID devices or read packet captures.
sysctl -n kern.muyu_keyboard_diag 2>/dev/null | awk '{
    for(i=1;i<=NF;i++)
        if($i~/^(frames|probe_err|mt_sent|read_err|write_err|bad_frame|mouse_sent|hid_err|queries|ack_timeout|ack_reject|fw)=[0-9]+$/)
            print "kb_"$i
}'
sysctl -n machdep.muyu_touch_stats 2>/dev/null | awk '{
    for(i=1;i<=NF;i++)
        if($i~/^(frames|bad_hdr|spi_irqs|spi_fallbacks|wdog_reloads|pen_frames|pen_rel|pen_cap)=[0-9]+$/)
            print "touch_"$i
}'
sysctl -n kern.muyu_dp_port 2>/dev/null | awk '{
    for(i=1;i<=NF;i++)
        if($i~/^(epoch|notices|cc|mux|pin|lanes|hpd|last_irq)=[0-9]+$/ ||
           $i~/^svid=[[:xdigit:]][[:xdigit:]][[:xdigit:]][[:xdigit:]]$/ ||
           $i~/^state=(stale|detached|awaiting-pan|non-dp|conflict|hpd-low|hpd-high|unknown)$/)
            print "dp_"$i
}'
