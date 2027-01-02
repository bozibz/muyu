# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Synthetic P2A-16 sleep handoff and thermal votes. 硬件参数待对照 muyu 实时 FDT/厂商模块核实。"""
if __package__:
    from .sleep_model import SleepModel, Part
    from .dpu_slices_model import Panel
    from .wifi_awdl_model import Radio
    from .video_metal_budget_model import BufferObject, VideoCore
    from .tablet_ux_model import Sensors
    from .peripherals_usb_dp_cam_model import Usb
else:
    from sleep_model import SleepModel, Part
    from dpu_slices_model import Panel
    from wifi_awdl_model import Radio
    from video_metal_budget_model import BufferObject, VideoCore
    from tablet_ux_model import Sensors
    from peripherals_usb_dp_cam_model import Usb

verification_level = "host-only"


class ThermalVotes:
    verification_level = "host-only"
    switches = ("muyu-cpufreq", "muyu-bus-dcvs", "muyu-rpmh-unproxy", "muyu-thermal-shutdown")

    def __init__(self, *enabled):
        if set(enabled).difference(self.switches):
            raise ValueError("unknown control")
        self.flags = {s: int(s in enabled) for s in self.switches}
        self.now = 0
        self.high_until = self.mid_until = 0
        self.frozen = False
        self.drain_vote = True

    def sample(self, now, *, park=False, ac=False, demand="Low", emergency=False, trip=False):
        if now < self.now or demand not in ("Low", "Mid", "High"):
            raise ValueError("invalid sample")
        self.now = now
        profile = "Park" if park else "AC" if ac else "Battery"
        if not self.frozen:
            if demand == "High":
                self.high_until = now + 1500
            if demand != "Low":
                self.mid_until = now + 3000
        tier = "High" if now < self.high_until else "Mid" if now < self.mid_until else "Low"
        # A pending DMA floor is independent of optional performance boosts.
        votes = {}
        if not self.frozen and self.flags["muyu-cpufreq"]:
            votes["cpu"] = profile
        if not self.frozen and self.flags["muyu-bus-dcvs"]:
            votes["bus"] = tier
        if not self.frozen and self.flags["muyu-rpmh-unproxy"]:
            votes["rpmh"] = "unproxy"
        if trip and self.flags["muyu-thermal-shutdown"]:
            votes["shutdown"] = "synthetic-trip"
        if emergency or trip:
            votes.update(cpu="emergency-cap", gpu="ceiling")
        return votes


class SleepReplay:
    """One transaction. Radio restart uses a fresh session after quiescence."""
    verification_level = "host-only"

    def __init__(self):
        self.pm, self.votes = SleepModel(), ThermalVotes()
        self.radio, self.usb = Radio(), Usb()
        self.panel, self.sensors = Panel(), Sensors()
        self.gpu, self.video = BufferObject(), VideoCore()
        self.usb.snapshot("Device")
        self.usb.grant(self.usb.token)

    def _restore(self, now, progress=True):
        self.votes.drain_vote = True
        self.votes.frozen = False
        self.radio = Radio()
        if self.usb.sleeping:
            self.usb.invalidate("detach", stopped=True)
            self.usb.snapshot("Device")
            self.usb.grant(self.usb.token)
        if self.panel.state == "sleeping":
            token = self.panel.wake(now, 30)
            self.panel.complete(token, now + 1, 10)
            if not self.panel.frame(11 if progress else 10):
                return False
        self.sensors.first_frame()
        return True

    def suspend(self, *, freeze_ms=20, audio_ms=40, drain_ms=80, usb_stopped=True,
                pending=False):
        if self.pm.epoch or min(freeze_ms, audio_ms, drain_ms) < 0:
            return False
        epoch = self.pm.begin(0)
        self.votes.frozen = True
        self.sensors.sleep()
        token = self.radio.prepare_sleep(0)

        def cancel():
            self.pm.abort(epoch)
            self._restore(self.pm.now)
            return False

        # Audio and radio latencies share the same origin.
        for when, part in sorted(((freeze_ms, Part.WIFI_FREEZE), (audio_ms, Part.AUDIO))):
            ok = part == Part.AUDIO or self.radio.freeze_ack(token, when)
            if not self.pm.ack(epoch, part, when, ok=ok):
                return cancel()
        now = max(self.pm.now, drain_ms)
        if not self.pm.tick(epoch, now) or not self.radio.stop_wifi(token, drained=True):
            return cancel()
        self.radio.close_uart()
        for part in (Part.WIFI_STOP, Part.BT, Part.TOUCH):
            if not self.pm.ack(epoch, part, now):
                return cancel()
        ready = self.video.can_sleep() and self.gpu.sleep_ready(now)
        if not self.pm.ack(epoch, Part.VIDEO, now, ok=ready):
            return cancel()
        stopped = self.usb.invalidate("sleep", stopped=usb_stopped)
        if not self.pm.ack(epoch, Part.USB, now, ok=stopped):
            return cancel()
        if not self.pm.ack(epoch, Part.DPU, now, ok=self.panel.sleep()):
            return cancel()
        if not self.pm.ack(epoch, Part.UFS, now) or not self.pm.commit(epoch, now, pending=pending):
            return cancel()
        self.votes.drain_vote = False
        return True

    def wake(self, now, *, progress=True):
        if self.pm.state != "Sleeping" or now < self.pm.now:
            return False
        frame = self._restore(now, progress)
        return self.pm.wake(self.pm.epoch, now + 1, "power", first_frame=frame)
