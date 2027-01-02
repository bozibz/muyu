// SPDX-License-Identifier: BSD-3-Clause
// Included in the GLINK worker. No concurrent owners of the packet or the bus.
struct Playback {
  Window pins, reset[4], lpi;
  muyuaudio::PlaybackAmps amps;
  uint32_t saved[4], changed;
  ArSpeakerPlan plan;
  ArStep steps[32];
  unsigned stepCount = 0;
  ArSeq seq;
  ArPump pcm;
  uint32_t nextWriteToken = 0x4000u;
  uint8_t packet[512];
  uint32_t bytes;
  uint64_t due, timeout, health, end;
  bool started, running, streaming, bad, tone;
  int lastSlotTestSlot = -1;
  uint64_t slotTestStartAt = 0;
  static constexpr unsigned period = 480 * 4 * 2;
  struct EchoSlot { uint32_t ticket, sequence; bool usable; };
  EchoSlot echoSlot[AR_PUMP_MAX_SLOTS]{};
  bool ampsVerified = false;

  // Core Audio live transport state (guarded by gAudioLock across callbacks and worker).
  PianoOutputSink outputSink{};
  PianoOutputSink requestedSink{}, graphSink{}; // by value, including the opaque StartIO cookie
  uint32_t volume = 100, volumeLeft = 100, volumeRight = 100;
  uint32_t playbackEpoch = 0, openedEpoch = 0, failedEpoch = 0, generation = 0;
  uint32_t starts = 0, stops = 0, midStreamRestarts = 0, coreProbeAttempts = 0;
  int32_t lastLeftGainQ15 = 0, lastRightGainQ15 = 0;
  bool mute = false, requested = false, swapLR = false, attenDirty = false, eqEnabled = false, eqDirty = false;
  bool drcEnabled = true, highPrecision = false;
  bool selectO81 = false; // sampled at graph start, separate from the EQ enable
  unsigned acfSlot = 0u;
  uint32_t rotationDegrees = 0u;
  muyuaudio::SpeakerEq speakerEq{};
  muyuaudio::SpeakerDrc speakerDrc{};
  muyuaudio::PlaybackQuality quality{};
  uint16_t targetAtten = muyuaudio::kDefaultCoreAudioAtten, appliedAtten = 0;
  bool recheckAtten = false;
  bool coreReady = false, speakerFailed = false, sleeping = false, sleepDrainUnsafe = false;
  bool waitingForDsp = false; // owned by the GLINK worker
  uint32_t sleepReqSeq = 0, sleepAckSeq = 0;
  bool needUnmute = false, mutedOnStop = false, cleaning = false;
  bool powerMutedQueued = false, powerMutedFinished = false, powerMutedOk = false;
  uint64_t periodTicks = 0, coreProbeNextMs = 0, attenRetryAt = 0;
  uint64_t periods = 0, zeroPadPeriods = 0, missingFrames = 0, maxReturnUs = 0, lastReturnUs = 0;
  uint32_t ampRecoveries = 0;

  // Dedicated serialized async AW88261 I2C worker + policies (keeps GLINK thread non-blocking).
  IOLock *ampLock = nullptr;
  thread_call_t ampCall = nullptr;
  muyuaudio::AmpJobQueueState ampQueue{};
  muyuaudio::PrimeAnchorTracker primeTracker{};
  muyuaudio::AmpHealthPolicy healthPolicy{};
  muyuaudio::GraphLeftovers leftovers{};

  static muyuaudio::AmpHealthStatus mapHealthStatus(muyuaudio::PlaybackAmps::HealthResult hr) {
    switch (hr) {
      case muyuaudio::PlaybackAmps::HealthResult::Ok:
        return muyuaudio::AmpHealthStatus::Ok;
      case muyuaudio::PlaybackAmps::HealthResult::BusError:
        return muyuaudio::AmpHealthStatus::TransientBusError;
      case muyuaudio::PlaybackAmps::HealthResult::StatusGlitch:
        return muyuaudio::AmpHealthStatus::TransientStatusGlitch;
      case muyuaudio::PlaybackAmps::HealthResult::HardFault:
        return muyuaudio::AmpHealthStatus::HardFault;
    }
    return muyuaudio::AmpHealthStatus::TransientBusError;
  }

  static void ampWorkerEntry(thread_call_param_t param0, thread_call_param_t) {
    static_cast<Playback *>(param0)->runAmpWorker();
  }

  bool initAmpWorker() {
    if (ampLock && ampCall) return true;
    ampLock = IOLockAlloc();
    if (!ampLock) return false;
    ampCall = thread_call_allocate_with_options(
        ampWorkerEntry, this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
    if (!ampCall) {
      IOLockFree(ampLock);
      ampLock = nullptr;
      return false;
    }
    return true;
  }

  void drainAmpWorker() {
    if (!ampLock || !ampCall) return;
    IOLockLock(ampLock);
    ampQueue.beginDrain();
    IOLockUnlock(ampLock);
    thread_call_cancel_wait(ampCall);
    IOLockLock(ampLock);
    ampQueue.endDrain();
    IOLockUnlock(ampLock);
  }

  void destroyAmpWorker() {
    drainAmpWorker();
    if (ampCall) {
      thread_call_free(ampCall);
      ampCall = nullptr;
    }
    if (ampLock) {
      IOLockFree(ampLock);
      ampLock = nullptr;
    }
  }

  void resetAmpSession() {
    drainAmpWorker();
    if (!ampLock) return;
    IOLockLock(ampLock);
    ampQueue.resetSession();
    IOLockUnlock(ampLock);
  }

  // PlaybackAudioAtten always reports the request. Applied is the last
  // verified four-amp value in this graph, or 0 when no value is known.
  void publishAtten(uint16_t verified) {
    if (!gCfg.coreAudio) return;
    ampsVerified = verified != 0;
    if (!ampsVerified) {
      // Playback can keep its graph through a recovery. Do not claim
      // that a slot spanning that transition was acoustically rendered.
      for (auto &tag : echoSlot) tag = {};
      gEcho.reset();
    }
    if (auto *owner = audioOwner())
      owner->setProperty("PlaybackAudioAttenApplied", uint64_t(verified), 32);
  }

  void enqueueAmpJob(muyuaudio::AmpJobKind kind, uint16_t atten = 0, unsigned slot = 0) {
    if (!ampLock || !ampCall) return;
    if (kind == muyuaudio::AmpJobKind::Recover) publishAtten(0);
    IOLockLock(ampLock);
    const bool kick = ampQueue.submit(kind, atten, slot);
    IOLockUnlock(ampLock);
    if (kick) thread_call_enter(ampCall);
  }

  void requestMuteAsync() {
    if (ampLock && ampCall) {
      enqueueAmpJob(muyuaudio::AmpJobKind::Mute);
    } else {
      (void)amps.muteOnly();
    }
  }

  bool unmuteWithRetry(bool *hardFaultOut = nullptr) {
    return muyuaudio::runAmpUnmuteWithRetry(
        [this]() { return amps.unmute(); },
        [this]() { return amps.checkHealth() == muyuaudio::PlaybackAmps::HealthResult::HardFault; },
        [](uint32_t us) { sleepUs(nullptr, us); },
        hardFaultOut);
  }

  void handleUnmuteCompletion(uint64_t now, bool activeReq, const PianoOutputSink &sink,
                              bool unmuteOk, bool hasReport,
                              const uint16_t status[4], const uint16_t temp[4]) {
    if (!unmuteOk) {
      if (hasReport && status && temp) reportSnapshot(status, temp);
      if (streaming) abortGraph(ArSeqErrLocal, 0);
    } else if (streaming) {
      // A queued unmute can finish just as the DSP disconnects or a bad
      // WRITE_DONE is being unwound. Never signal StartIO for that graph.
      bool active = activeReq && gAudio.ready && !bad && !linkBroken() &&
                    !(slaveBits() & MUYU_ADSP_SMP2P_FATAL);
      if (gAudioLock) {
        IOLockLock(gAudioLock);
        active = active && requested && !sleeping && !audioStopping() && openedEpoch == playbackEpoch;
        IOLockUnlock(gAudioLock);
      }
      if (!active) {
        requestMuteAsync();
        mutedOnStop = true;
      } else if (sink.ready) {
        const uint64_t anchor = primeTracker.latchPostUnmuteAnchor(mach_absolute_time());
        sink.ready(sink.context, anchor);
        health = now + muyuaudio::AmpHealthPolicy::kNormalIntervalMs;
      }
    }
  }

  bool transportReady() const {
    return !waitingForDsp && gAudio.ready && !linkBroken() && !(slaveBits() & MUYU_ADSP_SMP2P_FATAL);
  }

  void onDspLost() {
    waitingForDsp = true;
    if (running) abortGraph(ArSeqErrDspDown, 1);
  }

  void onDspBack() {
    waitingForDsp = false;
    if (leftovers.unknownMapping) failedEpoch = 0;
    leftovers.reset();
    speakerFailed = false;
  }

  void runAmpWorker() {
    for (;;) {
      muyuaudio::AmpJobRequest req{};
      IOLockLock(ampLock);
      const bool has = ampQueue.popNext(req);
      IOLockUnlock(ampLock);
      if (!has) return;

      bool ok = false;
      bool hardFault = false;
      muyuaudio::AmpHealthStatus hStatus = muyuaudio::AmpHealthStatus::Ok;
      bool copyReport = false;

      switch (req.kind) {
        case muyuaudio::AmpJobKind::Mute:
          ok = amps.muteOnly();
          break;
        case muyuaudio::AmpJobKind::PowerMuted:
          ok = amps.powerMuted(sleepUs);
          copyReport = true;
          break;
        case muyuaudio::AmpJobKind::Unmute: {
          ok = unmuteWithRetry(&hardFault);
          copyReport = !ok;
          break;
        }
        case muyuaudio::AmpJobKind::Recover:
          ok = amps.recover(sleepUs, req.atten, req.acfSlot, &hardFault);
          copyReport = true;
          break;
        case muyuaudio::AmpJobKind::SetAtten:
          ok = amps.setAtten(req.atten, &hardFault);
          break;
        case muyuaudio::AmpJobKind::Health: {
          auto hr = amps.checkHealth();
          if (hr == muyuaudio::PlaybackAmps::HealthResult::HardFault) {
            sleepUs(nullptr, 1000u);
            hr = amps.checkHealth();
          }
          hStatus = mapHealthStatus(hr);
          ok = (hr == muyuaudio::PlaybackAmps::HealthResult::Ok);
          copyReport = !ok;
          break;
        }
        case muyuaudio::AmpJobKind::None:
          break;
      }

      IOLockLock(ampLock);
      const bool notify = ampQueue.finishJob(req, ok, hStatus, hardFault,
                                             copyReport ? amps.status : nullptr,
                                             copyReport ? amps.temp : nullptr);
      IOLockUnlock(ampLock);
      if (notify) wakeAudio();
    }
  }

  int pollAsyncPowerMuted() {
    if (powerMutedFinished) {
      powerMutedFinished = false;
      powerMutedQueued = false;
      return powerMutedOk ? 0 : -1;
    }
    if (!powerMutedQueued) {
      powerMutedQueued = true;
      enqueueAmpJob(muyuaudio::AmpJobKind::PowerMuted);
    }
    return ArLocalPending;
  }

  static void reportSnapshot(const uint16_t st[4], const uint16_t tp[4]) {
    say("play SYSST=%x/%x/%x/%x TEMP=%x/%x/%x/%x", st[0], st[1], st[2], st[3],
        tp[0], tp[1], tp[2], tp[3]);
  }

  bool acquire(uint16_t atten = muyuaudio::kDiagnosticAtten) {
    if (!mapWindow(pins, 0xf12c000, 8192)) return false;
    amps.bus.base = reinterpret_cast<volatile uint32_t *>(pins.va);
    for (unsigned i = 0; i < 4; ++i) {
      if (!mapWindow(reset[i], 0xf100000 + muyuaudio::kAmps[i].resetGpio * 4096u, 4096)) return false;
      amps.bus.reset[i] = reinterpret_cast<volatile uint32_t *>(reset[i].va);
    }
    if (!amps.bus.probe(amps.ids, sleepUs, true, true) || !amps.preset(sleepUs, atten, acfSlot)) return false;
    appliedAtten = atten;
    publishAtten(appliedAtten);
    recheckAtten = false;
    if (!gCfg.coreAudio) say("play Music muted matched=%#x", unsigned(amps.ids.matched));
    return muyupcm::preparePcmWindow();
  }

  void off() {
    drainAmpWorker();
    publishAtten(0);
    amps.shutdown();
    for (auto &w : reset) unmapWindow(w);
    unmapWindow(pins);
  }

  void report() {
    reportSnapshot(amps.status, amps.temp);
  }

  void restoreLpiMux() {
    if (!lpi.va) return;
    while (changed) {
      --changed;
      wr(lpi, changed * 4096u, saved[changed]);
    }
  }

  // Publish on the serialized worker, after the DAC is quiet. The period
  // loop only writes fixed-size in-kernel counters and timing records.
  void publishQuality() {
    auto *owner = audioOwner();
    if (!owner) return;
    const auto &s = quality.sum;
    owner->setProperty("PlaybackLastMeasuredFrames", s.frames, 64);
    owner->setProperty("PlaybackLastMissingFrames", missingFrames, 64);
    owner->setProperty("PlaybackLastShortPeriods", zeroPadPeriods, 64);
    owner->setProperty("PlaybackLastEqFrames", s.eqFrames, 64);
    owner->setProperty("PlaybackLastO81EqFrames", speakerEq.o81 ? s.eqFrames : uint64_t(0), 64);
    owner->setProperty("PlaybackLastDrcFrames", s.drcFrames, 64);
    owner->setProperty("PlaybackLastHighPrecisionFrames", s.highPrecisionFrames, 64);
    owner->setProperty("PlaybackLastEqSoftClipSamples", s.eqSoftClipSamples, 64);
    owner->setProperty("PlaybackLastMeasuredPeriods", s.periods, 64);
    owner->setProperty("PlaybackLastInputPeak", s.inputPeak, 32);
    owner->setProperty("PlaybackLastEqPeak", s.eqPeak, 32);
    owner->setProperty("PlaybackLastOutputPeak", s.outputPeak, 32);
    owner->setProperty("PlaybackLastFullScaleSamples", s.rails, 64);
    owner->setProperty("PlaybackLastCompressedFrames", s.compressed, 64);
    owner->setProperty("PlaybackLastCeilingFrames", s.limited, 64);
    owner->setProperty("PlaybackLastMinGainQ15", uint64_t(s.minGainQ15), 32);
    owner->setProperty("PlaybackLastRenderCpuMaxNs", s.maxCpuNs, 64);
    owner->setProperty("PlaybackLastRenderWallMaxNs", s.maxWallNs, 64);
    owner->setProperty("PlaybackLastRenderCpuTotalNs", s.cpuNs, 64);
    owner->setProperty("PlaybackLastRenderWallTotalNs", s.wallNs, 64);
    owner->setProperty("PlaybackLastRenderCpuOverruns", s.cpuOver, 64);
    owner->setProperty("PlaybackLastRenderWallOverruns", s.wallOver, 64);
    if (quality.validEvents()) {
      owner->setProperty("PlaybackLastTimingV1", quality.events, unsigned(sizeof(quality.events[0]) * quality.validEvents()));
    } else {
      owner->removeProperty("PlaybackLastTimingV1");
    }
    if (!s.periods) return;
    say("play DSP frames=%llu eq=%llu drc=%llu peak=%u/%u/%u compressed=%llu limited=%llu minQ15=%d rails=%llu",
        (unsigned long long)s.frames, (unsigned long long)s.eqFrames, (unsigned long long)s.drcFrames,
        s.inputPeak, s.eqPeak, s.outputPeak, (unsigned long long)s.compressed, (unsigned long long)s.limited,
        s.minGainQ15, (unsigned long long)s.rails);
    say("play render ns cpu-avg=%llu cpu-max=%llu wall-avg=%llu wall-max=%llu cpu-over=%llu wall-over=%llu",
        (unsigned long long)(s.cpuNs / s.periods), (unsigned long long)s.maxCpuNs,
        (unsigned long long)(s.wallNs / s.periods), (unsigned long long)s.maxWallNs,
        (unsigned long long)s.cpuOver, (unsigned long long)s.wallOver);
  }

  void finish() {
    gEcho.reset();
    off();
    restoreLpiMux();
    unmapWindow(lpi);
    changed = 0;
    bytes = 0;
    streaming = false;
    running = false;
    if (gCfg.coreAudio) {
      if (auto *owner = audioOwner()) owner->setProperty("PlaybackLastComplete", kOSBooleanFalse);
      publishQuality();
      if (seq.state == ArSeqDown && !seq.error && !seq.undo_errors) ++stops;
      if (auto *owner = audioOwner()) {
        owner->setProperty("PlaybackGraphStops", stops, 32);
        owner->setProperty("PlaybackLastReturnedPeriods", pcm.returned, 32);
        owner->setProperty("PlaybackLastStaleCompletions", pcm.stale, 32);
        owner->setProperty("PlaybackLastMaxReturnUs", maxReturnUs, 64);
        owner->setProperty("PlaybackLastGraphError", uint64_t(seq.error), 32);
        owner->setProperty("PlaybackLastUndoErrors", seq.undo_errors, 32);
        owner->setProperty("PlaybackLastComplete",
            seq.state == ArSeqDown && !seq.error && !seq.undo_errors && !cleaning &&
            primeTracker.readyNotified && quality.sum.periods ? kOSBooleanTrue : kOSBooleanFalse);
      }
      say("play CoreAudio end starts=%u stops=%u error=%d step=%d status=%#x undo=%u periods=%llu zero-pad=%llu "
          "missing=%llu max-return-us=%llu sent=%u done=%u",
          starts, stops, seq.error, seq.failed_step, seq.error_status, seq.undo_errors,
          (unsigned long long)periods, (unsigned long long)zeroPadPeriods, (unsigned long long)missingFrames,
          (unsigned long long)maxReturnUs, pcm.sent, pcm.returned);
    } else {
      say("play end error=%d step=%d status=%#x undo=%u sent=%u done=%u errors=%u bad=%u",
          seq.error, seq.failed_step, seq.error_status, seq.undo_errors,
          pcm.sent, pcm.returned, pcm.errors, unsigned(bad));
    }
  }

  uint64_t nextDeadline(uint64_t now) {
    if (!gCfg.coreAudio) {
      if (running) return due ? due : (now ? now : 1u);
      if (gCfg.slotTest && !started && slotTestStartAt) return slotTestStartAt;
      return 0u;
    }
    bool pendingStart = false, isSleeping = false;
    if (gAudioLock) {
      IOLockLock(gAudioLock);
      isSleeping = sleeping;
      const uint32_t curEpoch = playbackEpoch;
      pendingStart = requested && coreReady && !isSleeping && !speakerFailed &&
                     transportReady() && failedEpoch != curEpoch;
      IOLockUnlock(gAudioLock);
    }
    if (!running && !coreReady && !isSleeping && transportReady() && coreProbeAttempts > 0u &&
        coreProbeAttempts < 30u && coreProbeNextMs) {
      return coreProbeNextMs;
    }
    return muyuaudio::CoreAudioSessionPolicy::nextWorkerDeadline(
        running, due, coreReady && !speakerFailed, pendingStart, now);
  }

  void adjustAfterSleep(uint64_t sleptMs) {
    muyuaudio::CoreAudioSessionPolicy::adjustDeadline(due, sleptMs);
    muyuaudio::CoreAudioSessionPolicy::adjustDeadline(timeout, sleptMs);
    muyuaudio::CoreAudioSessionPolicy::adjustDeadline(health, sleptMs);
    muyuaudio::CoreAudioSessionPolicy::adjustDeadline(end, sleptMs);
    muyuaudio::CoreAudioSessionPolicy::adjustDeadline(coreProbeNextMs, sleptMs);
    muyuaudio::CoreAudioSessionPolicy::adjustDeadline(attenRetryAt, sleptMs);
    muyuaudio::CoreAudioSessionPolicy::adjustDeadline(slotTestStartAt, sleptMs);
    for (unsigned s = 0; s < AR_PUMP_MAX_SLOTS; ++s) {
      if (pcm.busy[s]) pcm.sent_ms[s] += uint32_t(sleptMs);
    }
  }

  int mux() {
    if (!mapWindow(lpi, 0x6e86000, 0x4000)) return -1;
    for (unsigned i = 0; i < 4; ++i) {
      const unsigned v = rd(lpi, i * 4096);
      if (v == ~0u || ((v >> 2) & 15) > 2) return -1;
      saved[i] = v;
      const unsigned cfg = (v & ~0x3ffu) | 0x2c8u | (i == 3 ? 1u : 0u);
      wr(lpi, i * 4096, cfg);
      ++changed;
      if ((rd(lpi, i * 4096) & 0x3ffu) != (cfg & 0x3ffu)) return -1;
    }
    say("play LPI6-9 active");
    return 0;
  }

  bool buildSpeakerPlan(uint32_t bufBytes, uint32_t tokenBase) {
    ar_speaker_defaults(&plan);
    plan.buffer_phys = muyupcm::pcmIova;
    plan.buffer_bytes = bufBytes;
    plan.owner = this;
    plan.amps_on = [](void *p) {
      auto &owner = *static_cast<Playback *>(p);
      if (gCfg.coreAudio && owner.ampLock && owner.ampCall) return owner.pollAsyncPowerMuted();
      const bool ok = owner.amps.powerMuted(sleepUs);
      owner.report();
      return ok ? 0 : -1;
    };
    plan.amps_off = [](void *p) {
      static_cast<Playback *>(p)->off();
      return 0;
    };
    unsigned n = 0, m = 0;
    const auto votes = ar_va_hold_steps(AR_HOLD_VOTES, &n);
    const auto speaker = ar_speaker_steps(&m);
    if (!votes || !n || n + m + 1 > 32) return false;
    for (unsigned i = 0; i < n; ++i) steps[i] = votes[i];
    auto &pin = steps[n++];
    pin.name = "LPI pinmux";
    pin.local = [](const ArSeq *s) {
      return static_cast<Playback *>(static_cast<ArSpeakerPlan *>(s->context)->owner)->mux();
    };
    pin.undo_local = [](const ArSeq *s) {
      static_cast<Playback *>(static_cast<ArSpeakerPlan *>(s->context)->owner)->restoreLpiMux();
      return 0;
    };
    for (unsigned i = 0; i < m; ++i) steps[n++] = speaker[i];
    stepCount = n;
    ar_seq_init(&seq, steps, n, 3, 7, tokenBase, &plan);
    return true;
  }

  void begin() {
    seq = {};
    started = true;
    lastSlotTestSlot = -1;
    if (!acquire(gCfg.slotTest ? muyuaudio::kDefaultCoreAudioAtten : muyuaudio::kDiagnosticAtten)) {
      bad = true;
      say("play setup failed ids=%x ch=%u reg=%x",
          amps.ids.matched, amps.failedChannel, amps.failedRegister);
      finish();
      return;
    }
    if (!buildSpeakerPlan(muyupcm::pcmBytes, 0x1200)) {
      bad = true;
      finish();
      return;
    }
    running = true;
    end = nowMs() + 8000;
  }

  void receive(const uint8_t *p, unsigned len, uint64_t rxTime = 0) {
    if (!running) return;
    if (seq.state == ArSeqWaiting) {
      if (bytes) return; // Backpressure: this command has not reached the DSP.
      const int rc = ar_seq_receive(&seq, p, len);
      if (rc != ArSeqIgnored) {
        if (!gCfg.coreAudio) {
          say("play ack token=%x op=%x status=%x",
              seq.pending_token, seq.last_opcode, seq.last_status);
        }
        due = 0;
      }
      return;
    }
    if (!streaming) return;
    ArAnswer a{};
    if (ar_parse(p, len, &a) == ArWriteDone && a.src_domain == 2 && a.dst_domain == 3 &&
        a.dst_port == AR_PORT_DATA && a.src_port == AR_IID_PLAY_SHMEM) {
      if (bytes && a.token == pcm.ticket[ar_pump_staged_slot(&pcm)]) {
        ++pcm.stale;
        return;
      }
      const int done = ar_pump_done(&pcm, &a);
      if (!done) return;
      if (done < 0) {
        bad = true;
        return;
      }
      if (gCfg.coreAudio) {
        const uint64_t rxUs = nowUs(nullptr);
        const auto stamp = echoSlot[pcm.last_slot];
        echoSlot[pcm.last_slot] = {};
        if (stamp.ticket & 1u) {
          const bool valid = stamp.usable && !bad && !cleaning && !mutedOnStop && primeTracker.readyNotified &&
              pcm.slots && pcm.last_slot == (pcm.returned - 1u) % pcm.slots &&
              uint32_t(rxUs/1000u) - pcm.sent_ms[pcm.last_slot] <= 2u * pcm.depth * 10u;
          const auto *samples = valid ?
              static_cast<const int16_t *>(muyupcm::pcmAt(pcm.last_slot * period)) : nullptr;
          gEcho.reference(samples, stamp.ticket, stamp.sequence, uint32_t(rxUs/1000u));
        }
        if (lastReturnUs && rxUs > lastReturnUs) {
          const uint64_t gap = rxUs - lastReturnUs;
          if (gap > maxReturnUs) maxReturnUs = gap;
        }
        lastReturnUs = rxUs;
        if (primeTracker.onPeriodDone(pcm.returned, rxTime)) {
          needUnmute = true;
        }
      }
    }
  }

  void fill(unsigned slot) {
    auto *dst = static_cast<int16_t *>(muyupcm::pcmAt(slot * period));
    if (gCfg.slotTest) {
      const int active = muyuaudio::muyu_fill_slot_test_period(dst, pcm.sent, amps.audible);
      if (active >= 0 && active != lastSlotTestSlot) {
        say("play slot-test slot=%d sent=%u", active, pcm.sent);
      }
      lastSlotTestSlot = active;
      muyupcm::dmaClean(dst, period);
      return;
    }
    // 1 kHz triangle, peak 1024/32768. Fade over the first and last 10 ms.
    for (unsigned i = 0; i < 480; ++i) {
      int sample = 0;
      if (amps.audible && pcm.sent >= 16 && pcm.sent < 46) {
        const int x = i % 48;
        const int gain = pcm.sent == 16 ? int(i) : pcm.sent == 45 ? 479 - int(i) : 480;
        sample = (x < 12 ? x : x < 36 ? 24 - x : x - 48) * 1024 * gain / (12 * 480);
      }
      for (unsigned j = 0; j < 4; ++j) dst[4 * i + j] = int16_t(sample);
    }
    muyupcm::dmaClean(dst, period);
  }

  void fillCore(unsigned slot, bool pullNow, const PianoOutputSink &sink) {
    echoSlot[slot] = {};
    auto *dst = static_cast<int16_t *>(muyupcm::pcmAt(slot * period));
    if (!pullNow || !sink.pull) {
      bzero(dst, period);
      muyupcm::dmaClean(dst, period);
      return;
    }
    // Pull stereo into the second half of the 4-channel TDM slot and spread from the front
    // so the 1.9 KiB stereo buffer stays off the kernel stack (each frame is read before overwrite).
    int16_t *stereo = dst + 480u * 2u;
    unsigned n = sink.pull(sink.context, stereo, 480, primeTracker.lastRxTime);
    if (n > 480) n = 480;
    uint32_t vol = 100, volL = 100, volR = 100, rotDeg = 0;
    bool muted = false, swap = false, eqOn = false, resetEq = false, drcOn = true, wide = false;
    if (gAudioLock) {
      IOLockLock(gAudioLock);
      vol = volume;
      volL = volumeLeft;
      volR = volumeRight;
      muted = mute;
      swap = swapLR;
      rotDeg = rotationDegrees;
      eqOn = eqEnabled;
      drcOn = drcEnabled;
      wide = highPrecision;
      echoSlot[slot] = {gEcho.ticket(), uint32_t(periods), n == 480 && ampsVerified && !muted && vol &&
                        (volL || volR) && !sleeping && requested && openedEpoch == playbackEpoch};
      resetEq = eqDirty;
      eqDirty = false;
      IOLockUnlock(gAudioLock);
    }
    ++periods;
    if (n < 480) {
      ++zeroPadPeriods;
      missingFrames += 480u - n;
    }
    const uint64_t wallStart = mach_absolute_time();
    const uint64_t cpuStart = thread_get_runtime_self();
    if (resetEq) {
      speakerEq.reset();
      if (speakerEq.o81) speakerDrc.reset();
    }
    const int32_t targetL = muyuaudio::muyu_channel_gain_q15(int(vol), int(volL), muted);
    const int32_t targetR = muyuaudio::muyu_channel_gain_q15(int(vol), int(volR), muted);
    const auto stats = muyuaudio::renderPeriod(dst, n, speakerEq, speakerDrc, eqOn, drcOn,
        lastLeftGainQ15, lastRightGainQ15, targetL, targetR, swap, rotDeg, wide);
    uint64_t cpuNs, wallNs;
    absolutetime_to_nanoseconds(thread_get_runtime_self() - cpuStart, &cpuNs);
    absolutetime_to_nanoseconds(mach_absolute_time() - wallStart, &wallNs);
    quality.record(stats, wallNs, cpuNs);
    muyupcm::dmaClean(dst, period);
  }

  void probeCoreReady() {
    ++coreProbeAttempts;
    Window p{}, r[4]{};
    if (!mapWindow(p, 0xf12c000, 8192)) {
      say("audio CoreAudio GPIO map failed attempt=%u", coreProbeAttempts);
      coreProbeNextMs = nowMs() + (coreProbeAttempts < 5u ? 2000u : 10000u);
      return;
    }
    muyuaudio::AmpBus bus{};
    bus.base = reinterpret_cast<volatile uint32_t *>(p.va);
    bool mapped = true;
    for (unsigned i = 0; i < 4; ++i) {
      if (!mapWindow(r[i], 0xf100000 + muyuaudio::kAmps[i].resetGpio * 4096u, 4096)) {
        mapped = false;
        break;
      }
      bus.reset[i] = reinterpret_cast<volatile uint32_t *>(r[i].va);
    }
    muyuaudio::Survey probed{};
    const bool idle = mapped && bus.probe(probed, sleepUs, true, false);
    for (auto &w : r) unmapWindow(w);
    unmapWindow(p);
#if __has_include(<MuyuAudioBank.h>)
    const bool hasBank = true;
#else
    const bool hasBank = false;
#endif
    if (!idle || probed.matched != 0xf || !hasBank || !muyupcm::preparePcmWindow()) {
      say("audio CoreAudio transport unavailable attempt=%u idle=%u matched=%#x bank=%u",
          coreProbeAttempts, unsigned(idle), unsigned(probed.matched), unsigned(hasBank));
      coreProbeNextMs = nowMs() + (coreProbeAttempts < 5u ? 2000u : 10000u);
      return;
    }
    nanoseconds_to_absolutetime(480ULL * 1000000000ULL / 48000ULL, &periodTicks);
    coreReady = true;
    coreProbeNextMs = 0;
    uint32_t gainQ15 = 0, gainLeftQ15 = 0, gainRightQ15 = 0;
    uint32_t attenProp = muyuaudio::kDefaultCoreAudioAtten;
    uint32_t rotProp = 0u;
    bool swapProp = false, eqProp = false, drcProp = true;
    unsigned acfProp = 0u;
    if (gAudioLock) {
      IOLockLock(gAudioLock);
      gainQ15 = mute ? 0u : uint32_t(erhai_output_volume_q15(int(volume)));
      gainLeftQ15 = uint32_t(muyuaudio::muyu_channel_gain_q15(int(volume), int(volumeLeft), mute));
      gainRightQ15 = uint32_t(muyuaudio::muyu_channel_gain_q15(int(volume), int(volumeRight), mute));
      attenProp = targetAtten;
      swapProp = swapLR;
      rotProp = rotationDegrees;
      eqProp = eqEnabled;
      drcProp = drcEnabled;
      acfProp = acfSlot;
      IOLockUnlock(gAudioLock);
    }
    say("audio CoreAudio transport ready matched=%#x atten=%#x swap=%u rot=%u eq=%u drc=%u acf=%u",
        unsigned(probed.matched), unsigned(attenProp), unsigned(swapProp), unsigned(rotProp),
        unsigned(eqProp), unsigned(drcProp), acfProp);
    if (auto *owner = audioOwner()) {
      owner->setProperty("PlaybackGainQ15", gainQ15, 32);
      owner->setProperty("PlaybackGainLeftQ15", gainLeftQ15, 32);
      owner->setProperty("PlaybackGainRightQ15", gainRightQ15, 32);
      owner->setProperty("PlaybackSwapLR", swapProp ? kOSBooleanTrue : kOSBooleanFalse);
      owner->setProperty("PlaybackSpeakerRotation", rotProp, 32);
      owner->setProperty("PlaybackEqEnabled", eqProp ? kOSBooleanTrue : kOSBooleanFalse);
      owner->setProperty("PlaybackDrcEnabled", drcProp ? kOSBooleanTrue : kOSBooleanFalse);
      owner->setProperty("PlaybackAcfSlot", uint64_t(acfProp), 32);
      owner->setProperty("DpAudioLiveEnabled", kOSBooleanFalse);
    }
    audioReady(1u);
  }

  bool beginCore(uint32_t epoch, const PianoOutputSink &sink, uint16_t atten) {
    gEcho.reset();
    for (auto &tag : echoSlot) tag = {};
    graphSink = sink;
    pcm = {};
    seq = {};
    bytes = 0;
    bad = false;
    needUnmute = false;
    mutedOnStop = false;
    powerMutedQueued = false;
    powerMutedFinished = false;
    powerMutedOk = false;
    attenRetryAt = 0;
    primeTracker.reset(periodTicks);
    healthPolicy.reset();
    resetAmpSession();
    lastLeftGainQ15 = 0;
    lastRightGainQ15 = 0;
    speakerEq.reset();
    speakerDrc.reset();
    quality.reset();
    if (gAudioLock) {
      IOLockLock(gAudioLock);
      speakerEq.o81 = selectO81;
      eqDirty = false;
      IOLockUnlock(gAudioLock);
    } else {
      speakerEq.o81 = selectO81;
      eqDirty = false;
    }
    if (auto *owner = audioOwner())
      owner->setProperty("PlaybackO81ProfileLatched", speakerEq.o81 ? kOSBooleanTrue : kOSBooleanFalse);
    periods = 0;
    zeroPadPeriods = 0;
    missingFrames = 0;
    maxReturnUs = 0;
    lastReturnUs = 0;
    if (epoch != openedEpoch) midStreamRestarts = 0;
    openedEpoch = epoch;
    const uint32_t tokenBase = 0x10000000u | ((++generation & 0x7ffffu) << 9);
    if (leftovers.unknownMapping) {
      failedEpoch = epoch;
      say("play CoreAudio mapping unconfirmed, waiting for DSP reconnect");
      if (sink.stopped) sink.stopped(sink.context, 1);
      return false;
    }
    if (leftovers.uncertain()) {
      cleaning = true;
      if (!buildSpeakerPlan(muyupcm::pcmDirectionBytes, tokenBase)) {
        cleaning = false;
        failedEpoch = epoch;
        finish();
        if (sink.stopped) sink.stopped(sink.context, 1);
        return false;
      }
      ar_seq_init_cleanup(&seq, steps, stepCount, 3, 7, tokenBase, &plan, leftovers.handle);
      seq.retry_undos = leftovers.undoMask;
      say("play CoreAudio clearing unconfirmed graph state handle=%#x", leftovers.handle);
      running = true;
      streaming = false;
      due = 0;
      return true;
    }
    cleaning = false;
    if (!acquire(atten)) {
      failedEpoch = epoch;
      say("play CoreAudio setup failed ids=%x ch=%u reg=%x",
          amps.ids.matched, amps.failedChannel, amps.failedRegister);
      finish();
      if (sink.stopped) sink.stopped(sink.context, 1);
      return false;
    }
    if (!buildSpeakerPlan(muyupcm::pcmDirectionBytes, tokenBase)) {
      failedEpoch = epoch;
      finish();
      if (sink.stopped) sink.stopped(sink.context, 1);
      return false;
    }
    running = true;
    streaming = false;
    due = 0;
    return true;
  }

  void abortGraph(int err, int dspDown) {
    gEcho.reset();
    if (gCfg.coreAudio && ampLock && ampCall) requestMuteAsync();
    else amps.muteOnly();
    if (!dspDown && bytes && seq.state == ArSeqWaiting) ar_seq_not_sent(&seq);
    streaming = false;
    bytes = 0;
    ar_seq_abort(&seq, err, dspDown);
  }

  void drainAmpCompletions(uint64_t now, bool activeReq, const PianoOutputSink &sink) {
    if (!ampLock) return;
    IOLockLock(ampLock);
    const muyuaudio::AmpJobResult done = ampQueue.takeCompleted();
    IOLockUnlock(ampLock);

    if (done.powerMutedDone) {
      powerMutedFinished = true;
      powerMutedOk = done.powerMutedOk;
      if (done.hasReport) reportSnapshot(done.status, done.temp);
    }
    if (done.attenDone) {
      if (done.attenUncertain) {
        // tickCore handles this fault once, before it can queue another write.
        publishAtten(0);
        bad = true;
        return;
      }
      if (done.attenOk) {
        const bool wroteHw = (done.attenValue != appliedAtten);
        appliedAtten = done.attenValue;
        attenRetryAt = 0;
        if (gAudioLock) {
          IOLockLock(gAudioLock);
          attenDirty = targetAtten != appliedAtten;
          IOLockUnlock(gAudioLock);
        } else {
          attenDirty = false;
        }
        recheckAtten = false;
        publishAtten(appliedAtten);
        if (wroteHw) {
          say("play CoreAudio atten updated %#x", unsigned(appliedAtten));
        }
      } else {
        attenRetryAt = now + muyuaudio::AmpHealthPolicy::kRetryIntervalMs;
      }
    }
    if (done.unmuteDone) {
      handleUnmuteCompletion(now, activeReq, sink, done.unmuteOk, done.hasReport, done.status, done.temp);
    }
    if (done.healthDone && streaming && activeReq) {
      const auto action = healthPolicy.onHealthResult(done.healthStatus);
      if (action == muyuaudio::AmpHealthAction::Continue) {
        health = now + muyuaudio::AmpHealthPolicy::kNormalIntervalMs;
      } else if (action == muyuaudio::AmpHealthAction::RetrySoon) {
        if (done.hasReport) reportSnapshot(done.status, done.temp);
        say("play CoreAudio amp transient health=%u consec=%u (continuing)",
            unsigned(done.healthStatus), healthPolicy.consecutiveFailures);
        health = now + muyuaudio::AmpHealthPolicy::kRetryIntervalMs;
      } else if (action == muyuaudio::AmpHealthAction::RecoverAmps) {
        if (done.hasReport) reportSnapshot(done.status, done.temp);
        say("play CoreAudio amp recovery attempt=%u/%u",
            healthPolicy.recoveriesAttempted, muyuaudio::AmpHealthPolicy::kMaxRecoveries);
        enqueueAmpJob(muyuaudio::AmpJobKind::Recover, appliedAtten, acfSlot);
        health = now + muyuaudio::AmpHealthPolicy::kNormalIntervalMs;
      } else {
        if (done.hasReport) reportSnapshot(done.status, done.temp);
        say("play CoreAudio amp health abort status=%u recoveries=%u",
            unsigned(done.healthStatus), healthPolicy.recoveriesAttempted);
        abortGraph(ArSeqErrLocal, 0);
      }
    }
    if (done.recoverDone && streaming && activeReq) {
      if (done.hasReport) reportSnapshot(done.status, done.temp);
      const auto action = healthPolicy.onRecoveryResult(done.recoverOk, done.recoverHardFault);
      if (action == muyuaudio::AmpHealthAction::Continue) {
        ++ampRecoveries;
        recheckAtten = true;
        if (auto *owner = audioOwner()) {
          owner->setProperty("PlaybackAmpRecoveries", ampRecoveries, 32);
        }
        say("play CoreAudio amp recovery succeeded total=%u", ampRecoveries);
        health = now + muyuaudio::AmpHealthPolicy::kNormalIntervalMs;
      } else if (action == muyuaudio::AmpHealthAction::RecoverAmps) {
        say("play CoreAudio amp recovery retry attempt=%u/%u",
            healthPolicy.recoveriesAttempted, muyuaudio::AmpHealthPolicy::kMaxRecoveries);
        enqueueAmpJob(muyuaudio::AmpJobKind::Recover, appliedAtten, acfSlot);
        health = now + muyuaudio::AmpHealthPolicy::kNormalIntervalMs;
      } else {
        say("play CoreAudio amp recovery exhausted hardFault=%u", unsigned(done.recoverHardFault));
        abortGraph(ArSeqErrLocal, 0);
      }
    }
  }

  bool sendPending(uint64_t now, bool activeReq) {
    if (!bytes) return true;
    if (streaming) {
      if (!activeReq) {
        ar_pump_cancel_staged(&pcm);
        bytes = 0;
        return true;
      }
      if (ar_pump_check(&pcm, uint32_t(now))) {
        abortGraph(ArSeqErrTimeout, 0);
        return true;
      }
    } else if (seq.state == ArSeqWaiting && (now >= timeout || (!activeReq && !seq.pending_undo))) {
      bytes = 0;
      ar_seq_not_sent(&seq);
      return true;
    }
    const int rc = sendAudio(packet, bytes);
    if (rc == QcomGlinkOk) {
      bytes = 0;
      if (seq.state == ArSeqWaiting) timeout = now + muyuaudio::kAnswerTimeoutMs;
      return true;
    }
    if (rc == QcomGlinkAgain) {
      due = now + 1;
      return false;
    }
    if (seq.state == ArSeqWaiting) {
      bytes = 0;
      ar_seq_not_sent(&seq);
    } else abortGraph(ArSeqErrAnswer, 0);
    return true;
  }

  void tickCore() {
    bool req = false, reqAttenDirty = false, isSleeping = false;
    uint32_t curEpoch = 0, reqSleepSeq = 0;
    uint16_t reqAtten = muyuaudio::kDefaultCoreAudioAtten;
    PianoOutputSink sink{};
    if (gAudioLock) {
      IOLockLock(gAudioLock);
      req = requested;
      curEpoch = playbackEpoch;
      sink = running ? graphSink : requestedSink;
      reqAtten = targetAtten;
      reqAttenDirty = attenDirty;
      isSleeping = sleeping;
      reqSleepSeq = sleepReqSeq;
      IOLockUnlock(gAudioLock);
    }
    const uint64_t nowCheck = nowMs();
    if (!coreReady && coreProbeAttempts < 30u && nowCheck >= coreProbeNextMs && !isSleeping && !audioStopping() &&
        transportReady()) {
      probeCoreReady();
    }
    if (!coreReady || audioStopping()) {
      if (running) {
        if (streaming ||
            (seq.state != ArSeqUnwinding && !(seq.state == ArSeqWaiting && seq.pending_undo) &&
             seq.state != ArSeqDown && seq.state != ArSeqFailed)) {
          abortGraph(ArSeqErrAbort, 0);
        }
      } else {
        if (req && !audioStopping() && coreProbeAttempts >= 5u && failedEpoch != curEpoch) {
          failedEpoch = curEpoch;
          if (sink.stopped) sink.stopped(sink.context, 1);
        }
        if (gAudioLock && sleepAckSeq != reqSleepSeq) {
          IOLockLock(gAudioLock);
          sleepAckSeq = reqSleepSeq;
          IOLockUnlock(gAudioLock);
        }
        return;
      }
    }
    if (!running) {
      if (isSleeping) {
        if (gAudioLock) {
          IOLockLock(gAudioLock);
          if (leftovers.uncertain()) sleepDrainUnsafe = true;
          sleepAckSeq = reqSleepSeq;
          IOLockUnlock(gAudioLock);
        }
        return;
      }
      if (gAudioLock && sleepAckSeq != reqSleepSeq) {
        IOLockLock(gAudioLock);
        sleepAckSeq = reqSleepSeq;
        IOLockUnlock(gAudioLock);
      }
      // A live HAL may span a DSP restart. Starting a graph before the new
      // framework is ready would exhaust its recovery budget on an empty link.
      if (!req || failedEpoch == curEpoch || !transportReady()) return;
      if (speakerFailed) {
        failedEpoch = curEpoch;
        if (sink.stopped) sink.stopped(sink.context, 1);
        return;
      }
      if (!beginCore(curEpoch, sink, reqAtten)) return;
    }

    const uint64_t now = nowMs();
    const bool activeReq = req && openedEpoch == curEpoch && !isSleeping && !audioStopping();
    due = bytes ? now + 1 : now + 20;
    drainAmpCompletions(now, activeReq, sink);
    if (gAudioLock) {
      IOLockLock(gAudioLock);
      reqAtten = targetAtten;
      reqAttenDirty = attenDirty;
      IOLockUnlock(gAudioLock);
    }
    if ((reqAttenDirty || recheckAtten) && activeReq && !cleaning && !bad && !seq.error &&
        !mutedOnStop && now >= attenRetryAt) {
      bool busy = false;
      if (ampLock && ampCall) {
        IOLockLock(ampLock);
        busy = ampQueue.isBusy(muyuaudio::AmpJobKind::SetAtten) ||
               ampQueue.isBusy(muyuaudio::AmpJobKind::Mute) ||
               ampQueue.isBusy(muyuaudio::AmpJobKind::Recover) ||
               ampQueue.completed.attenDone || ampQueue.completed.recoverDone;
        IOLockUnlock(ampLock);
      }
      if (busy) {
        // Keep a fast A -> B -> A change until the in-flight write of B completes.
      } else if (!recheckAtten && reqAtten == appliedAtten) {
        if (gAudioLock) {
          IOLockLock(gAudioLock);
          if (targetAtten == reqAtten) attenDirty = false;
          IOLockUnlock(gAudioLock);
        } else {
          attenDirty = false;
        }
      } else if (ampLock && ampCall) {
        enqueueAmpJob(muyuaudio::AmpJobKind::SetAtten, reqAtten, acfSlot);
      } else {
        bool uncertain = false;
        if (amps.setAtten(reqAtten, &uncertain)) {
          appliedAtten = reqAtten;
          recheckAtten = false;
          attenRetryAt = 0;
          if (gAudioLock) {
            IOLockLock(gAudioLock);
            if (targetAtten == reqAtten) attenDirty = false;
            IOLockUnlock(gAudioLock);
          } else {
            attenDirty = false;
          }
          publishAtten(appliedAtten);
          say("play CoreAudio atten updated %#x", unsigned(appliedAtten));
        } else if (uncertain) {
          publishAtten(0);
          bad = true;
        } else {
          attenRetryAt = now + muyuaudio::AmpHealthPolicy::kRetryIntervalMs;
        }
      }
    }
    if (!gAudio.ready || linkBroken() || (slaveBits() & MUYU_ADSP_SMP2P_FATAL)) {
      abortGraph(ArSeqErrDspDown, 1);
    } else if (bad) {
      bad = false;
      abortGraph(ArSeqErrLocal, 0);
    }
    if (!sendPending(now, activeReq)) return;
    if (seq.state == ArSeqWaiting && now >= timeout) {
      say("play timeout token=%x", seq.pending_token);
      bytes = 0;
      ar_seq_timeout(&seq);
    }
    if (!cleaning && !streaming && !activeReq && seq.state != ArSeqUp && seq.state != ArSeqUnwinding &&
        !(seq.state == ArSeqWaiting && seq.pending_undo) &&
        seq.state != ArSeqDown && seq.state != ArSeqFailed) {
      ar_seq_abort(&seq, ArSeqErrAbort, 0);
    }
    if (!cleaning && seq.state == ArSeqUp && !streaming) {
      if (!activeReq) {
        ar_seq_stop(&seq);
      } else {
        uint64_t addr = 0;
        if (ar_dsp_address(plan.buffer_phys, plan.stream_id, &addr) ||
            ar_pump_init(&pcm, addr, seq.handle, AR_PORT_DATA, 8, period, 4, 500)) {
          requestMuteAsync();
          ar_seq_abort(&seq, ArSeqErrBuild, 0);
        } else {
          pcm.token_base = nextWriteToken;
          streaming = true;
          health = now + muyuaudio::AmpHealthPolicy::kNormalIntervalMs;
          ++starts;
          if (auto *owner = audioOwner()) {
            owner->setProperty("PlaybackGraphStarts", starts, 32);
          }
          say("play CoreAudio graph running handle=%#x starts=%u", seq.handle, starts);
        }
      }
    }
    if (streaming) {
      if (needUnmute) {
        needUnmute = false;
        if (activeReq) {
          if (ampLock && ampCall) {
            enqueueAmpJob(muyuaudio::AmpJobKind::Unmute);
          } else {
            // Synchronous fallback when async amp worker is unavailable (consistent with
            // plan.amps_on / pollAsyncPowerMuted) so unmute() is never silently dropped.
            const bool ok = unmuteWithRetry();
            handleUnmuteCompletion(now, activeReq, sink, ok, !ok, amps.status, amps.temp);
          }
        }
      }
      if (streaming && !activeReq) {
        if (!mutedOnStop) {
          requestMuteAsync();
          mutedOnStop = true;
        }
        if (!pcm.in_flight) {
          streaming = false;
          ar_seq_stop(&seq);
        }
      }
      while (streaming && activeReq && !bytes) {
        const int slot = ar_pump_free_slot(&pcm);
        if (slot < 0) break;
        const bool pullNow = primeTracker.shouldPull(pcm.returned);
        fillCore(unsigned(slot), pullNow, sink);
        bytes = ar_pump_write(&pcm, packet, sizeof packet, uint32_t(now));
        nextWriteToken = ar_pump_next_token(&pcm);
        if (!bytes) {
          requestMuteAsync();
          streaming = false;
          ar_seq_abort(&seq, ArSeqErrBuild, 0);
          break;
        }
        if (!sendPending(now, activeReq)) break;
      }
      if (streaming && ar_pump_check(&pcm, uint32_t(now))) abortGraph(ArSeqErrTimeout, 0);
      if (streaming && activeReq && primeTracker.readyNotified && now >= health && ampLock && ampCall) {
        IOLockLock(ampLock);
        const bool busy = ampQueue.isBusy(muyuaudio::AmpJobKind::Health) ||
                          ampQueue.isBusy(muyuaudio::AmpJobKind::Recover) ||
                          ampQueue.isBusy(muyuaudio::AmpJobKind::Unmute) ||
                          ampQueue.isBusy(muyuaudio::AmpJobKind::Mute);
        IOLockUnlock(ampLock);
        if (!busy) {
          enqueueAmpJob(muyuaudio::AmpJobKind::Health);
          health = now + muyuaudio::AmpHealthPolicy::kNormalIntervalMs;
        }
      }
    }
    if (!bytes && seq.state != ArSeqWaiting && seq.state != ArSeqUp &&
        seq.state != ArSeqDown && seq.state != ArSeqFailed) {
      bytes = ar_seq_next(&seq, packet, sizeof packet);
      timeout = now + muyuaudio::kAnswerTimeoutMs;
      if (!sendPending(now, activeReq)) return;
    }
    if (seq.state == ArSeqFailed || seq.state == ArSeqDown) {
      if (cleaning) {
        leftovers.record(seq);
        cleaning = false;
        finish();
        if (isSleeping && gAudioLock) {
          IOLockLock(gAudioLock);
          if (leftovers.uncertain()) sleepDrainUnsafe = true;
          sleepAckSeq = reqSleepSeq;
          IOLockUnlock(gAudioLock);
        }
        say("play CoreAudio cleanup %s undo=%u timeouts=%u",
            leftovers.uncertain() ? "unconfirmed" : "done", seq.undo_errors, seq.timeouts);
        if (seq.dsp_down) return;
        if (!leftovers.uncertain() && req && openedEpoch == curEpoch && !isSleeping && !audioStopping() &&
            !speakerFailed) {
          (void)beginCore(curEpoch, sink, reqAtten);
        } else if (req && openedEpoch == curEpoch && !isSleeping && !audioStopping()) {
          failedEpoch = openedEpoch;
          if (sink.stopped) sink.stopped(sink.context, 1);
        }
        return;
      }
      leftovers.record(seq);
      finish();
      if (isSleeping && gAudioLock) {
        IOLockLock(gAudioLock);
        if (leftovers.uncertain()) sleepDrainUnsafe = true;
        sleepAckSeq = reqSleepSeq;
        IOLockUnlock(gAudioLock);
      }
      if (!primeTracker.readyNotified) {
        if (openedEpoch == curEpoch || speakerFailed) {
          failedEpoch = openedEpoch;
          if (sink.stopped) sink.stopped(sink.context, 1);
        }
      } else if (req && openedEpoch == curEpoch && !isSleeping && !audioStopping()) {
        if (!speakerFailed && midStreamRestarts < 3u) {
          ++midStreamRestarts;
          say("play CoreAudio mid-stream recovery attempt=%u", midStreamRestarts);
        } else {
          failedEpoch = openedEpoch;
          say("play CoreAudio mid-stream recovery exhausted restarts=%u failed=%u",
              midStreamRestarts, unsigned(speakerFailed));
          if (sink.stopped) sink.stopped(sink.context, 1);
        }
      }
      return;
    }
  }

  void tick() {
    if (gCfg.coreAudio) {
      tickCore();
      return;
    }
    if (!gCfg.play || audioStopping()) return;
    if (!started && gAudio.ready && pmicUp() &&
        !linkBroken() && !(slaveBits() & MUYU_ADSP_SMP2P_FATAL)) {
      if (gCfg.slotTest) {
        const uint64_t now = nowMs();
        if (!slotTestStartAt) {
          slotTestStartAt = now + 5000u;
          say("play slot-test scheduled in 5000 ms");
        }
        if (now < slotTestStartAt) return;
      }
      begin();
    }
    if (!running) return;
    const uint64_t now = nowMs();
    due = now + 3;
    if (!gAudio.ready || linkBroken() || (slaveBits() & MUYU_ADSP_SMP2P_FATAL)) {
      bad = true;
      finish();
      return;
    }
    if (streaming && (now >= end || ar_pump_check(&pcm, uint32_t(now)))) bad = true;
    if (streaming && !bad && now >= health) {
      if (!amps.healthy()) {
        report();
        bad = true;
      }
      health = now + (gCfg.slotTest ? 250u : 40u);
    }
    if (bad || now >= end) {
      say("play abort now=%llu end=%llu late=%u errs=%u bad=%u sent=%u done=%u",
          (unsigned long long)now, (unsigned long long)end,
          pcm.late, pcm.errors, unsigned(bad), pcm.sent, pcm.returned);
      off();
      streaming = false;
      bytes = 0;
      ar_seq_abort(&seq, ArSeqErrAbort, 0);
      bad = false;
      end = now + 5000;
    }
    if (seq.state == ArSeqWaiting && now >= timeout) {
      say("play timeout token=%x", seq.pending_token);
      bytes = 0;
      ar_seq_timeout(&seq);
    }
    if (!bytes && seq.state != ArSeqWaiting && seq.state != ArSeqUp) {
      bytes = ar_seq_next(&seq, packet, sizeof packet);
      timeout = nowMs() + (gCfg.slotTest ? 1500u : 700u);
      if (bytes) {
        say("play command token=%x op=%x bytes=%u",
            seq.pending_token, seq.pending_opcode, bytes);
      }
    }
    if (seq.state == ArSeqFailed || seq.state == ArSeqDown) {
      finish();
      return;
    }
    if (seq.state == ArSeqUp && !streaming) {
      uint64_t addr = 0;
      if (ar_dsp_address(plan.buffer_phys, plan.stream_id, &addr) ||
          ar_pump_init(&pcm, addr, seq.handle, AR_PORT_DATA, 8, period, 4, gCfg.slotTest ? 1500u : 200u)) {
        bad = true;
        return;
      }
      streaming = true;
      end = nowMs() + (gCfg.slotTest ? 20000u : 1500u);
      say("play PCM up handle=%x", seq.handle);
    }
    if (streaming) {
      const unsigned targetPeriods = gCfg.slotTest ? muyuaudio::kSlotTestTotalPeriods : 54u;
      if (gCfg.tone && !tone && pcm.returned >= 10) {
        tone = true;
        if (!amps.unmute()) {
          bad = true;
          off();
          return;
        }
        say("play tone enabled after %u silent completions", pcm.returned);
        end = nowMs() + (gCfg.slotTest ? 18000u : 750u);
      }
      if (pcm.returned >= targetPeriods) {
        report();
        off();
        streaming = false;
        bytes = 0;
        ar_seq_stop(&seq);
        end = now + 5000;
        return;
      }
      if (gCfg.slotTest) {
        bool sendAgain = false;
        if (bytes) {
          const int rc = sendAudio(packet, bytes);
          if (rc == QcomGlinkOk) {
            bytes = 0;
            due = now + 1;
          } else if (rc == QcomGlinkAgain) {
            due = now + 1;
            sendAgain = true;
          } else {
            bad = true;
            off();
          }
        }
        while (streaming && !bad && !bytes && !sendAgain && pcm.sent < targetPeriods) {
          const int slot = ar_pump_free_slot(&pcm);
          if (slot < 0) break;
          fill(unsigned(slot));
          bytes = ar_pump_write(&pcm, packet, sizeof packet, uint32_t(now));
          if (!bytes) {
            bad = true;
            off();
            break;
          }
          const int rc = sendAudio(packet, bytes);
          if (rc == QcomGlinkOk) {
            bytes = 0;
            due = now + 1;
          } else if (rc == QcomGlinkAgain) {
            due = now + 1;
            sendAgain = true;
            break;
          } else {
            bad = true;
            off();
            break;
          }
        }
        if (sendAgain) return;
      } else if (!bytes) {
        const int slot = ar_pump_free_slot(&pcm);
        if (slot >= 0 && pcm.sent < targetPeriods) {
          fill(unsigned(slot));
          bytes = ar_pump_write(&pcm, packet, sizeof packet, uint32_t(now));
        }
      }
    }
    if (bytes) {
      const int rc = sendAudio(packet, bytes);
      if (rc == QcomGlinkOk) {
        bytes = 0;
        due = now + 1;
      } else if (rc != QcomGlinkAgain) {
        bad = true;
        off();
      }
    }
  }
};
Playback playback{};
