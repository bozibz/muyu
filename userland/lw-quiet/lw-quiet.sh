#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# piano-lw-quiet (LT-D10): keep password login working while silencing Apple's audiomxd CPU storm
# at the login window. While nobody owns /dev/console (root, nobody, or empty), audiomxd spins in
# a BTAudioRoutingRequest retry loop ("No user logged in" -> "audioaccessoryd died" -> retry),
# burning ~1.3 cores alongside configd churn. This daemon sends SIGSTOP to audiomxd while no user
# is logged in and immediately sends SIGCONT on console user login (handling launchd restarts too).
# Kill-switches: boot-arg piano-lw-quiet=0 or muyu-lw-quiet=0. Root, pure POSIX sh, 2 s poll.
args=$(/usr/sbin/sysctl -n kern.piano_bootargs 2>/dev/null)
[ -n "$args" ] || args=$(/usr/sbin/sysctl -n kern.bootargs 2>/dev/null)
case " $args " in
  *" piano-lw-quiet=0 "*|*" muyu-lw-quiet=0 "*) exit 0 ;;
esac
stopped=""
resume() { [ -n "$stopped" ] && /bin/kill -CONT "$stopped" 2>/dev/null; stopped=""; }
trap 'resume; exit 0' TERM INT HUP EXIT
while :; do
  u=$(/usr/bin/stat -f %Su /dev/console 2>/dev/null)
  p=$(/usr/bin/pgrep -x audiomxd 2>/dev/null | /usr/bin/head -1)
  if [ "$u" = root ] || [ "$u" = nobody ] || [ -z "$u" ]; then
    if [ -n "$p" ] && [ "$p" != "$stopped" ]; then
      resume
      /bin/kill -STOP "$p" 2>/dev/null && stopped=$p && /usr/bin/logger -t piano-lw-quiet "audiomxd $p stopped (no console user)"
    fi
  else
    resumed=""
    if [ -n "$stopped" ]; then
      resumed=$stopped
      /usr/bin/logger -t piano-lw-quiet "audiomxd $stopped continued (console user $u)"
      resume
    fi
    if [ -n "$p" ] && [ "$p" != "$resumed" ]; then
      case "$(/bin/ps -o state= -p "$p" 2>/dev/null)" in
        *T*)
          /bin/kill -CONT "$p" 2>/dev/null && /usr/bin/logger -t piano-lw-quiet "audiomxd $p continued after restart (console user $u)"
          ;;
      esac
    fi
  fi
  /bin/sleep 2
done
