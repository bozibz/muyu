#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Clean-room boot state monitor, UserAccountUpdater hang guard, and crash report
# emitter for xiaomipad7pro-macos.
#
# Design reference: onepluspad-2pro-macos image/bringup/erhai-state.sh
# (BSD-2-Clause-Patent, commits 14e8ca7f & 469beef7).
#
# Runs as a one-shot root LaunchDaemon (org.muyu.state-watch) and exits cleanly
# after two consecutive healthy desktop passes (0 idle wakeups once settled),
# unless muyu-watch-forever=1 is present in kern.bootargs or --forever is passed.
floor=0
build_utc_file="${MUYU_STATE_CLOCK_BUILD:-/private/var/db/muyu-build-utc}"
clock_file="${MUYU_STATE_CLOCK_LAST:-/private/var/db/muyu-clock}"
if [ -f "$build_utc_file" ] && read -r utc < "$build_utc_file"; then
    floor=$(/bin/date -j -u -f %m%d%H%M%Y.%S "$utc" +%s 2>/dev/null || echo 0)
fi
if [ -f "$clock_file" ]; then
    last=$(/usr/bin/stat -f %m "$clock_file" 2>/dev/null || echo 0)
    [ "$last" -gt "$floor" ] && floor=$last
fi
if [ "$floor" -gt "$(/bin/date -u +%s)" ]; then
    /bin/date -u "$(/bin/date -j -u -r "$floor" +%m%d%H%M%Y.%S)" >/dev/null 2>&1 &&
        printf 'MUYU-STATE clock raised to the floor %s\n' "$(/bin/date -u -r "$floor" +%Y-%m-%dT%H:%M:%SZ)"
fi
exec /usr/bin/perl - "$@" <<'PERL'
use strict;
use warnings;
use File::Find qw(find);
use JSON::PP;
use POSIX qw(setsid strftime);
use Time::HiRes qw(clock_gettime CLOCK_MONOTONIC sleep);

my $watch = grep { $_ eq '--watch' } @ARGV;
my $forever = grep { $_ eq '--forever' } @ARGV;

my $console_path       = $ENV{MUYU_STATE_CONSOLE}            || '/dev/console';
my $sysctl_bin         = $ENV{MUYU_STATE_SYSCTL}             || '/usr/sbin/sysctl';
my $ps_bin             = $ENV{MUYU_STATE_PS}                 || '/bin/ps';
my $log_bin            = $ENV{MUYU_STATE_LOG}                || '/usr/bin/log';
my $sample_bin         = $ENV{MUYU_STATE_SAMPLE}             || '/usr/bin/sample';
my $diag_root          = $ENV{MUYU_STATE_DIAG_ROOT};
my $poll_sec           = defined $ENV{MUYU_STATE_POLL_SEC}           ? (0 + $ENV{MUYU_STATE_POLL_SEC})           : 15;
my $updater_max_passes = defined $ENV{MUYU_STATE_UPDATER_MAX_PASSES} ? int($ENV{MUYU_STATE_UPDATER_MAX_PASSES}) : 20;
my $max_passes         = defined $ENV{MUYU_STATE_MAX_PASSES}         ? int($ENV{MUYU_STATE_MAX_PASSES})         : 0;
my $foreground         = $ENV{MUYU_STATE_FOREGROUND} ? 1 : 0;

if (!$forever && open(my $ba, '-|', $sysctl_bin, '-n', 'kern.bootargs')) {
    my $line = <$ba>;
    close $ba;
    $forever = 1 if defined $line && $line =~ /\bmuyu-watch-forever=1\b/;
}

sub read_boot_time {
    if (open(my $bt, '-|', $sysctl_bin, '-n', 'kern.boottime')) {
        my $line = <$bt>;
        close $bt;
        return $1 if defined $line && $line =~ /\bsec\s*=\s*(\d+)/;
    }
    return 0;
}

my $boot_time = read_boot_time();
if ($watch && !$foreground) {
    # Release launchd/caller only after the child has left the caller's process group.
    pipe(my $reader, my $writer) or die "pipe: $!";
    my $pid = fork();
    defined $pid or die "fork: $!";
    if ($pid) {
        close $writer;
        exit(defined getc($reader) ? 0 : 1);
    }
    close $reader;
    defined(setsid()) or die "setsid: $!";
    print {$writer} "+" or die "reporter startup: $!";
    close $writer;
}
open(STDOUT, '>', $console_path) or die "console ($console_path): $!";
$| = 1;

my @services = qw(WindowServer loginwindow Dock Finder SystemUIServer opendirectoryd fskitd logd cryptexd apsd);
my (%read_file, %incomplete, %reported, %deferred);
my $last_window_pid  = 0;
my $window_exits     = 0;
my $budget           = defined $ENV{MUYU_STATE_BUDGET}         ? int($ENV{MUYU_STATE_BUDGET})         : 6144;
my $window_reserve   = defined $ENV{MUYU_STATE_WINDOW_RESERVE} ? int($ENV{MUYU_STATE_WINDOW_RESERVE}) : 1792;
my $json             = JSON::PP->new->utf8;

my @diag_roots = defined $diag_root && length $diag_root
    ? ("$diag_root/lib-diag", "$diag_root/db", "$diag_root/mobile-crash", glob("$diag_root/users/*/diag"))
    : ('/Library/Logs/DiagnosticReports', '/private/var/db',
       '/private/var/mobile/Library/Logs/CrashReporter', glob('/Users/*/Library/Logs/DiagnosticReports'));
my $hang_report = defined $diag_root && length $diag_root
    ? "$diag_root/lib-diag/UserAccountUpdater-hang.txt"
    : '/Library/Logs/DiagnosticReports/UserAccountUpdater-hang.txt';

sub field {
    my ($value, $limit) = @_;
    return '-' unless defined $value && !ref $value && length $value;
    $value =~ s/[^ -~]/?/g;
    return substr($value, 0, $limit);
}

sub read_report {
    my ($path) = @_;
    open(my $in, '<:raw', $path) or return (0);
    my $first = <$in>;
    return (0) unless defined $first;
    my $header = eval { $json->decode($first) };
    if (ref($header) eq 'HASH') {
        if (exists $header->{threads}) {
            return (1) unless ref($header->{threads}) eq 'ARRAY';
            return (1, $header, $header);
        }
        # OSAnalytics bug_type 309 is a JSON crash report; other IPS types (e.g. 298 Jetsam) have no threads array.
        return (1) if defined $header->{bug_type} && $header->{bug_type} ne '309';
        return (1) if defined $header->{app_name} && $reported{$header->{app_name}};
        local $/;
        my $rest = <$in>;
        if (!defined $rest || $rest !~ /\S/) {
            return (defined $header->{bug_type} ? 0 : 1);
        }
        my $body = eval { $json->decode($rest) };
        return (0) unless ref($body) eq 'HASH';
        return (1) unless ref($body->{threads}) eq 'ARRAY';
        return (1, $body, $header);
    }
    local $/;
    my $rest = <$in>;
    my $raw = $first . (defined $rest ? $rest : '');
    my ($head, $used) = eval { $json->decode_prefix($raw) };
    return (0) unless ref($head) eq 'HASH';
    my $body = $head;
    if (!exists $body->{threads}) {
        return (1) if defined $head->{bug_type} && $head->{bug_type} ne '309';
        $body = eval { $json->decode(substr($raw, $used)) };
    }
    return (0) unless ref($body) eq 'HASH';
    return (1) unless ref($body->{threads}) eq 'ARRAY';
    return (1, $body, $head);
}

sub crash_summary {
    my ($body, $name) = @_;
    my $threads = $body->{threads};
    my $index = $body->{faultingThread};
    ($index) = grep { $threads->[$_]{triggered} } 0 .. $#$threads unless defined $index;
    my $ex = $body->{exception} || {};
    my $term = $body->{termination} || {};
    my $reason = $term->{indicator} // $term->{reason};
    $reason //= join(' ', @{$term->{reasons}}) if ref($term->{reasons}) eq 'ARRAY';
    $reason //= join(' ', @{$term->{details}}) if ref($term->{details}) eq 'ARRAY';
    my $out = sprintf "MUYU-CRASH process=%s exception=%s signal=%s codes=%s termination=%s/%s reason=%s thread=%s\n",
        field($name, 70), field($ex->{type}, 40), field($ex->{signal}, 30), field($ex->{codes}, 80),
        field($term->{namespace}, 48), field($term->{code}, 30), field($reason, 160), field($index, 8);
    my $thread = defined $index ? $threads->[$index] : undef;
    my $frames = $thread ? ($thread->{frames} || []) : [];
    my $images = $body->{usedImages} || [];
    for my $n (0 .. $#$frames) {
        last if $n == 10;
        my $f = $frames->[$n];
        my $image = defined $f->{imageIndex} ? $images->[$f->{imageIndex}] : undef;
        $image ||= {};
        my $binary = $image->{name} // $image->{path} // $image->{uuid};
        $binary =~ s{.*/}{} if defined $binary;
        $out .= sprintf "  %02d %s+0x%x %s+%d\n", $n, field($binary, 44), $f->{imageOffset} // 0,
            field($f->{symbol}, 70), $f->{symbolLocation} // 0;
    }
    return $out;
}

sub new_reports {
    if ($budget <= 0) {
        %incomplete = ();
        return 0;
    }
    my $bt = read_boot_time();
    $boot_time = $bt if $bt;
    my @roots = grep { -d $_ } @diag_roots;
    my (@paths, %modified, %stamp);
    {
        # Some protected directories are unreadable even to the system daemon.
        local $SIG{__WARN__} = sub {
            warn @_ unless $_[0] =~ /Can't opendir\(.*\): (?:Operation not permitted|Permission denied)/;
        };
        find({no_chdir => 1, wanted => sub {
            my $p = $File::Find::name;
            return unless $p =~ /\.ips\z/i && !$read_file{$p} && !-l $p;
            my @st = stat($p);
            return unless @st && -f _;
            if ($boot_time && $st[9] < $boot_time) {
                $read_file{$p} = 1;
                return;
            }
            $modified{$p} = $st[9];
            $stamp{$p} = "$st[7]:$st[9]";
            push @paths, $p;
        }}, @roots) if @roots;
    }
    # Prioritize the first WindowServer crash report even during a storm of unrelated crashes.
    @paths = sort { ($b =~ m{/WindowServer[-_]}i) <=> ($a =~ m{/WindowServer[-_]}i)
                    || $modified{$a} <=> $modified{$b} || $a cmp $b } @paths;
    my ($emitted, %next_incomplete) = (0);
    for my $path (@paths) {
        my ($complete, $body, $header) = read_report($path);
        if (!$complete) {
            # ReportCrash may still be writing this file; stop retrying if unchanged across a full poll interval.
            if (defined $incomplete{$path} && $incomplete{$path} eq $stamp{$path}) {
                $read_file{$path} = 1;
            } else {
                $next_incomplete{$path} = $stamp{$path};
            }
            next;
        }
        $read_file{$path} = 1;
        next unless $body;
        my $name = $body->{procName} // $header->{app_name} // $header->{name};
        next if !defined $name || $reported{$name};
        my $reserve = ($name eq 'WindowServer' || $reported{WindowServer}) ? 0 : $window_reserve;
        my $available = $budget - $reserve;
        my $summary = crash_summary($body, $name);
        my @lines = split /(?<=\n)/, $summary;
        if (@lines && length($lines[0]) > $available) {
            # Defer until a WindowServer crash releases its reserve; do not re-read on unrelated polls.
            $deferred{$path} = 1 if $reserve && length($lines[0]) <= $budget;
            next;
        }
        $reported{$name} = 1;
        for my $line (@lines) {
            last if length($line) > $available;
            print $line;
            $available -= length($line);
            $budget -= length($line);
            $emitted = 1;
        }
        if ($name eq 'WindowServer' && %deferred) {
            delete $read_file{$_} for keys %deferred;
            %deferred = ();
        }
    }
    %incomplete = %next_incomplete;
    return $emitted;
}

sub window_exit_log {
    my ($previous, $current, $seconds) = @_;
    my $heading = "MUYU-WS-EXIT pid=$previous next=$current\n";
    # Reserve space for the summary line and CRLF expansion on the serial console.
    my $capacity = 2048 - length($heading) - 72;
    my @tail;
    my $bytes = 0;
    my $pid = open(my $pipe, '-|');
    unless (defined $pid) { print $heading, "log show: fork failed\n"; return; }
    if (!$pid) {
        open(STDERR, '>&', STDOUT) or exit 1;
        my $start = strftime('%Y-%m-%d %H:%M:%S', localtime(time - $seconds));
        exec $log_bin, 'show', '--directory', '/private/var/db/diagnostics',
            '--start', $start, '--process', "$previous", '--info', '--no-pager', '--style', 'compact';
        exit 1;
    }
    local $SIG{ALRM} = sub { kill 'KILL', $pid; };
    alarm 10;  # Keep watching even if logd stalls during a crash.
    while (my $line = <$pipe>) {
        $line =~ s/[\r\n]+\z//;
        next if !$line || $line =~ /^(?:Timestamp\s|Filtering the log data|Log\s+-\s+Default:|Activity\s+-)/;
        $line = substr($line, 0, 100) . ' ... ' . substr($line, -300) if length($line) > 405;
        push @tail, $line;
        $bytes += length($line) + 2;
        $bytes -= length(shift @tail) + 2 while @tail > 30 || $bytes > $capacity;
    }
    close $pipe;
    my $status = $?;
    alarm 0;
    print $heading, map { "$_\n" } @tail;
    print "MUYU-WS-LOG lines=", scalar(@tail), " wait_status=$status\n";
}

# loginwindow waits indefinitely for Apple's UserAccountUpdater after a macOS update.
# If the same PID is still running after ~5 minutes (21 x 15 s), sample it and terminate
# it with SIGKILL so login can proceed to Dock and Finder.
sub end_hung_updater {
    my ($pid) = @_;
    system($^X, '-e', 'alarm 30; exec @ARGV', $sample_bin, $pid, '2', '-file', $hang_report);
    print "MUYU-LOGIN account updater $pid hung, ended: $hang_report\n";
    kill 'KILL', $pid;
}

if ($watch && open(my $limits, '-|', $sysctl_bin, 'kern.maxvnodes', 'kern.maxproc',
                  'kern.maxfiles', 'kern.maxfilesperproc', 'kern.nbuf')) {
    my @values = <$limits>;
    close $limits;
    chomp @values;
    print "MUYU-LIMITS ", join(' ', @values), "\n";
}

my $next = clock_gettime(CLOCK_MONOTONIC);
my $last_sample = $next;
my $healthy_passes = 0;
my $updater_passes = 0;
my $last_updater_pid = 0;
my $passes = 0;

while (1) {
    my %running;
    my ($window_pid, $updater_pid, $sampled) = (0, 0, 0);
    if (open(my $ps, '-|', $ps_bin, '-Aww', '-o', 'pid=,comm=')) {
        while (<$ps>) {
            chomp;
            next unless /^\s*(\d+)\s+(.+)$/;
            my ($pid, $name) = ($1, $2);
            $name =~ s{.*/}{};
            $running{$name} = 1;
            $window_pid = $pid if $name eq 'WindowServer';
            $updater_pid = $pid if $name eq 'UserAccountUpdater';
        }
        $sampled = close $ps;
    }
    my $uid = (stat($console_path))[4];
    my $user = !defined($uid) ? 'unknown' : ($uid == 0 ? 'root' : (getpwuid($uid) // $uid));
    printf "MUYU-STATE uptime_s=%d %s console_user=%s\n", clock_gettime(CLOCK_MONOTONIC),
        join(' ', map { "$_=" . ($running{$_} // 0) } @services), $user;

    my $window_exited = 0;
    if ($watch && $sampled) {
        my $now = clock_gettime(CLOCK_MONOTONIC);
        if ($last_window_pid && $last_window_pid != $window_pid) {
            $window_exited = 1;
            if ($window_exits < 3) {
                ++$window_exits;
                my $seconds = int($now - $last_sample) + 5;
                window_exit_log($last_window_pid, $window_pid, $seconds > 20 ? $seconds : 20);
            }
        }
        $last_window_pid = $window_pid;
        $last_sample = $now;
    }

    my $reported_now = new_reports();
    last unless $watch;

    if ($updater_pid) {
        $updater_passes = ($updater_pid == $last_updater_pid) ? $updater_passes + 1 : 1;
        $last_updater_pid = $updater_pid;
        if ($updater_passes > $updater_max_passes) {
            end_hung_updater($updater_pid);
            $updater_passes = 0;
            $last_updater_pid = 0;
        }
    } else {
        $updater_passes = 0;
        $last_updater_pid = 0;
    }

    if ($sampled && $running{WindowServer} && $running{Dock} && $running{Finder} && $running{SystemUIServer}
        && !$window_exited && !$reported_now && !%incomplete && !$updater_pid) {
        ++$healthy_passes;
        if (!$forever && $healthy_passes >= 2) {
            print "MUYU-STATE settled\n";
            last;
        }
    } else {
        $healthy_passes = 0;
    }

    ++$passes;
    last if $max_passes > 0 && $passes >= $max_passes;

    if ($poll_sec > 0) {
        $next += $poll_sec;
        my $now = clock_gettime(CLOCK_MONOTONIC);
        $next += $poll_sec while $next <= $now;
        sleep($next - $now);
    }
}
PERL
