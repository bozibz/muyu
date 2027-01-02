// SPDX-License-Identifier: BSD-2-Clause-Patent
// Full-duplex AudioReach capture pipeline and WCD9395 mic self-test on upper PCM half.

static void wakeCaptureJob() { wakeAudio(); }

struct Capture {
  static constexpr unsigned kChannels = 2u;
  static constexpr unsigned kPeriodFrames = 240u;
  static constexpr unsigned kPeriodBytes = kPeriodFrames * kChannels * sizeof(int16_t);
  static constexpr unsigned kSlots = 16u;
  static constexpr unsigned kDepth = 4u;
  static constexpr unsigned kFifoFrames = 16384u;
  static constexpr unsigned kDataPort = AR_PORT_DATA + 1u;
  static_assert(kSlots * kPeriodBytes <= muyupcm::pcmDirectionBytes, "capture slots exceed upper PCM half");
  static_assert(kPeriodBytes % 64u == 0, "capture slots cannot share a cache line");

  enum Phase { Idle, Cleanup, ClockUp, HardwareOn, Graph, HardwareOff, ClockDown };

  bool initialized = false, hardwareAvailable = false, readyPublished = false, wasReady = false;
  Phase phase = Idle;
  ArMicPlan plan = {};
  ArSeq clocks = {};
  ArSeq graph = {};
  ArPump pump = {};
  uint8_t packet[512] = {};
  unsigned bytes = 0;
  bool pendingIsData = false;
  uint64_t deadline = 0, due = 0, lastStats = 0;
  uint32_t epoch = 0, openedEpoch = 0, tokenBase = 0;
  uint32_t nextReadToken = 0x60000010u;
  bool want = false, clientWant = false, attempted = false, dspLost = false, streaming = false, cleaningGraph = false;
  // The channel may come back before the old local hardware job completes.
  // Its clock votes and graph still belong to the retired DSP instance.
  bool retired = false;
  muyuaudio::GraphLeftovers graphLeft = {}, clocksLeft = {};
  uint32_t tapClients = 0;
  PianoTapHeader *tap = nullptr;
  // Either consumer can keep the graph alive while the other restarts.
  // A period issued before that restart belongs only to the surviving side.
  struct Readers { uint32_t hal, tap, echo; };
  Readers readers{}, issued[kSlots]{};
  // Worker-owned. A single early 5 ms block for the optional PTAP path,
  // never a DMA pointer. The ordinary HAL FIFO is always filled immediately.
  struct EarlyTap {
    uint64_t atMs, references, resets;
    uint32_t echo, consumer, session;
    int16_t samples[kPeriodFrames*kChannels];
  } early{};
  uint64_t earlyCount = 0, earlyAligned = 0, earlyLate = 0, earlyDiscarded = 0;
  uint64_t echoSnapshot = 0;
  static constexpr unsigned kHoldMs = 5;
  bool sleeping = false, sleepDrainUnsafe = false;
  uint32_t sleepReqSeq = 0, sleepAckSeq = 0;
  int16_t fifo[kFifoFrames][kChannels] = {};
  unsigned wr = 0, rd = 0, frames = 0, level = 100u, starts = 0, stops = 0, dropped = 0, prmReleased = 0;
  bool mute = false;
  bool echoEnabled = false;
  void refreshEchoLocked(bool renew = false) {
    const bool active = echoEnabled && !gCfg.micTest && tap && tapClients && !mute && level && !sleeping;
    gEcho.arm(active, renew && (active || (gEcho.ticket() & 1u)));
  }
  void setEchoLocked(bool enabled) {
    if (enabled == echoEnabled) return;
    echoEnabled = enabled;
    ++readers.tap;
    audio_tap_discard(tap);
    refreshEchoLocked(true);
  }
  void sleepBoundaryLocked(bool sleep) {
    if (sleeping == sleep) return;
    sleeping = sleep;
    frames = wr = rd = 0;
    ++readers.hal;
    ++readers.tap;
    audio_tap_discard(tap);
    refreshEchoLocked(true);
  }
  bool micTestArmed = false, micTestStarted = false, micTestStopping = false, micTestDone = false;
  uint64_t micTestStartAt = 0, micTestStopAt = 0, micTestStamp = 0;
  bool micTestStreaming = false, micTestInterrupted = false;
  // READ_DONE metadata only. Each graph has its own first buffer and first
  // partial return. Zero is reserved for "none" in the 1-based sequence.
  uint32_t firstBytes = 0, firstOffset = 0, firstPayload = 0;
  uint32_t shortIndex = 0, shortBytes = 0, initialDepth = 0;
  muyuaudio::StereoMeter meter{};
  muyuaudio::MicIsolation isolation{};
  muyuaudio::StereoMeter steady{};
  unsigned micPass = 0;
  uint32_t testSleepSeq = 0;
  uint32_t lastClockUndoErr = 0, lastGraphUndoErr = 0, midStreamRestarts = 0;
  bool wantRecovery = false;

  bool enabled() const { return gCfg.captureHwEnabled && (gCfg.coreAudioMic || gCfg.micTest); }
  bool active() const { return phase != Idle; }
  bool commandPending() const {
    return ((phase == ClockUp || phase == ClockDown) && clocks.state == ArSeqWaiting) ||
           (phase == Graph && graph.state == ArSeqWaiting) ||
           (phase == Cleanup && (cleaningGraph ? graph : clocks).state == ArSeqWaiting);
  }
  bool usable() const {
    return hardwareAvailable && !dspLost && gAudio.ready && !linkBroken() && !(slaveBits() & MUYU_ADSP_SMP2P_FATAL);
  }
  bool needsStartLocked() const { return want && (!attempted || openedEpoch != epoch); }

  void setPropStr(const char *k, const char *v) {
    if (auto *owner = audioOwner()) owner->setProperty(k, v);
  }
  void setPropU32(const char *k, uint64_t v) {
    if (auto *owner = audioOwner()) owner->setProperty(k, v, 32);
  }
  void setPropU64(const char *k, uint64_t v) {
    if (auto *owner = audioOwner()) owner->setProperty(k, v, 64);
  }

  void setPhase(Phase p, const char *label) {
    phase = p;
    setPropStr("CaptureStartupPhase", label);
  }

  void startJob(bool on) {
    setPhase(on ? HardwareOn : HardwareOff, on ? "enabling capture hardware" : "disabling capture hardware");
  }

  void initIfNeeded() {
    if (initialized || !gAudioLock) return;
    initialized = true;
    hardwareAvailable = muyucapture::initializeHardwareJobs(gAudioLock, wakeCaptureJob);
    if (!hardwareAvailable) {
      setPropStr("CaptureStartupPhase", "hardware work allocation failed");
    }
  }

  void updateWantLocked() {
    const bool next = clientWant || tapClients > 0u;
    if (want == next) return;
    want = next;
    ++epoch;
    frames = wr = rd = 0;
  }

  void requestLocked(bool input) {
    if (clientWant != input) {
      clientWant = input;
      ++readers.hal;
      frames = wr = rd = 0;
    }
    updateWantLocked();
  }

  uint32_t tapGainQ15Locked() const {
    return level == 0u ? 0u : uint32_t(piano_audio_input_q15(int(level)));
  }

  void setTapLocked(PianoTapHeader *header) {
    if (tap != header) {
      ++readers.tap;
      audio_tap_discard(tap);
    }
    tap = header;
    refreshEchoLocked(true);
    if (!tap) return;
    audio_tap_control(tap, tapGainQ15Locked(), mute);
    __atomic_store_n(&tap->clients, tapClients, __ATOMIC_RELAXED);
  }

  int tapClientLocked(int delta) {
    const bool wasOpen = tapClients != 0;
    if (delta > 0) {
      ++tapClients;
      if (tap) __atomic_add_fetch(&tap->opens, 1u, __ATOMIC_RELAXED);
    } else if (delta < 0 && tapClients > 0u) {
      --tapClients;
    }
    if (wasOpen != (tapClients != 0)) {
      ++readers.tap;
      audio_tap_discard(tap);
      refreshEchoLocked(true);
    }
    if (tap) __atomic_store_n(&tap->clients, tapClients, __ATOMIC_RELAXED);
    updateWantLocked();
    return int(tapClients);
  }

  unsigned popLocked(int16_t *dst, unsigned count) {
    if (!want || !dst || !count) return 0;
    const unsigned n = count < frames ? count : frames;
    if (!n) return 0;
    const unsigned first = n < kFifoFrames - rd ? n : kFifoFrames - rd;
    if (first) memcpy(dst, fifo[rd], first * sizeof(fifo[0]));
    if (n > first) memcpy(dst + first * kChannels, fifo, (n - first) * sizeof(fifo[0]));
    rd = (rd + n) % kFifoFrames;
    frames -= n;
    if (mute || level == 0u) {
      bzero(dst, n * sizeof(fifo[0]));
    } else if (level != 100u) {
      const int32_t gainQ15 = piano_audio_input_q15(int(level));
      for (unsigned i = 0; i < n * kChannels; ++i) dst[i] = int16_t((int32_t(dst[i]) * gainQ15) >> 15);
    }
    return n;
  }

  void controlLocked(int gain, int muted) {
    const bool wasQuiet = mute || !level;
    if (gain >= 0) level = gain > 100 ? 100u : uint32_t(gain);
    if (muted >= 0) mute = muted != 0;
    const bool quiet = mute || !level;
    if (wasQuiet != quiet) {
      frames = wr = rd = 0;
      // During mute all returns deliver silence. Reads issued while
      // muted cannot become live just because they finish after unmute.
      if (!quiet) { ++readers.hal; ++readers.tap; }
    }
    audio_tap_control(tap, tapGainQ15Locked(), mute);
    refreshEchoLocked();
  }

  void adjustAfterSleep(uint64_t sleptMs) {
    if (deadline) deadline += sleptMs;
    if (due) due += sleptMs;
    if (lastStats) lastStats += sleptMs;
    if (micTestStartAt) micTestStartAt += sleptMs;
    if (micTestStopAt) micTestStopAt += sleptMs;
    for (unsigned s = 0; s < AR_PUMP_MAX_SLOTS; ++s) {
      if (pump.busy[s]) pump.sent_ms[s] += uint32_t(sleptMs);
    }
  }

  uint64_t nextDeadline(uint64_t now) {
    if (!enabled()) return 0;
    uint64_t dl = due;
    // The last GLINK response can move us to a new sub-sequence without
    // actually sending its first command. There may be no further IRQ.
    if (!bytes && (phase == Cleanup || phase == ClockUp || phase == ClockDown ||
                   (phase == Graph && !streaming)) && !commandPending() && audioUp())
      dl = now ? now : 1u;
    if (phase == Cleanup) {
      if ((cleaningGraph ? graph : clocks).state == ArSeqWaiting && deadline && (!dl || deadline < dl)) dl = deadline;
    } else if (phase == ClockUp || phase == ClockDown) {
      if (clocks.state == ArSeqWaiting && deadline && (!dl || deadline < dl)) dl = deadline;
    } else if (phase == Graph) {
      if (graph.state == ArSeqWaiting && deadline && (!dl || deadline < dl)) dl = deadline;
      if (streaming) {
        const uint64_t nextPoll = lastStats ? lastStats + 1000ULL : now + 20ULL;
        if (!dl || nextPoll < dl) dl = nextPoll;
      }
    } else if (phase == HardwareOn || phase == HardwareOff) {
      const uint64_t poll = now + 20ULL;
      if (!dl || poll < dl) dl = poll;
    } else if (phase == Idle && !audioStopping()) {
      bool wantStart = false;
      if (gAudioLock) {
        IOLockLock(gAudioLock);
        wantStart = sleepAckSeq != sleepReqSeq || (usable() && needsStartLocked() && !sleeping);
        IOLockUnlock(gAudioLock);
      }
      if (wantStart) {
        const uint64_t poll = now + 5ULL;
        if (!dl || poll < dl) dl = poll;
      }
    }
    if (gCfg.micTest && !micTestDone && micTestArmed && !micTestStarted && micTestStartAt && (!dl || micTestStartAt < dl)) {
      dl = micTestStartAt;
    }
    if (gCfg.micTest && micTestStarted && !micTestStopping && micTestStopAt && (!dl || micTestStopAt < dl)) {
      dl = micTestStopAt;
    }
    if (gCfg.micTest && micTestStopping && !micTestDone && phase == Idle) dl = now ? now : 1u;
    // Allow an ACK at the exact 5 ms boundary to run before timing out.
    if (early.echo && (!dl || early.atMs+kHoldMs+1 < dl)) dl = early.atMs+kHoldMs+1;
    return dl;
  }

  void publishFailure(const ArSeq &s) {
    setPropStr("CaptureLastFailedStep", ar_seq_step_name(&s, s.failed_step));
    setPropU32("CaptureLastGraphError", uint64_t(s.error));
    setPropU32("CaptureLastDSPStatus", s.error_status);
    say("capture failed step=%s error=%d dspStatus=%#x undoErr=%u",
        ar_seq_step_name(&s, s.failed_step), s.error, s.error_status, s.undo_errors);
  }

  void enterIdle() {
    discardEarly();
    retired = false;
    if (gAudioLock) {
      IOLockLock(gAudioLock);
      frames = rd = wr = 0;
      if (wantRecovery && hardwareAvailable && !dspLost && want && epoch == openedEpoch && !sleeping && !audioStopping()) {
        wantRecovery = false;
        ++midStreamRestarts;
        attempted = false;
        say("capture CoreAudio mid-stream recovery attempt=%u", midStreamRestarts);
      } else {
        wantRecovery = false;
      }
      IOLockUnlock(gAudioLock);
    } else {
      wantRecovery = false;
    }
    setPhase(Idle, !hardwareAvailable ? "capture unavailable" : dspLost ? "waiting for the DSP to come back" : "idle");
  }

  bool stillWanted() {
    if (!gAudioLock) return false;
    IOLockLock(gAudioLock);
    const bool keep = want && epoch == openedEpoch && !sleeping && !audioStopping();
    IOLockUnlock(gAudioLock);
    return keep && !dspLost && !retired;
  }

  bool sendPending(uint64_t now) {
    if (!bytes) return true;
    // GLINK can refuse a send indefinitely. A packet staged in our buffer
    // has not reached the DSP and must never cross into another graph.
    if (pendingIsData && (!streaming || !stillWanted())) {
      ar_pump_cancel_staged(&pump);
      bytes = 0;
      due = 0;
      return true;
    }
    ArSeq &seq = phase == Graph || (phase == Cleanup && cleaningGraph) ? graph : clocks;
    const bool expired = now >= deadline || (!pendingIsData && !seq.pending_undo && !stillWanted());
    const int rc = expired ? QcomGlinkAgain : sendAudio(packet, bytes);
    if (rc == QcomGlinkOk) {
      const bool wasData = pendingIsData;
      bytes = 0;
      due = 0;
      if (!wasData) deadline = now + muyuaudio::kAnswerTimeoutMs;
      return true;
    }
    if (rc == QcomGlinkAgain && !expired) {
      due = now + 1ULL;
      return false;
    }
    bytes = 0;
    due = 0;
    if (gCfg.micTest) micTestInterrupted = true;
    if (pendingIsData) {
      streaming = false;
      ar_seq_abort(&graph, expired ? ArSeqErrTimeout : ArSeqErrAnswer, 0);
    } else {
      ar_seq_not_sent(&seq);
    }
    return false;
  }

  void sendStep(ArSeq &s, uint64_t now, bool allow) {
    if (s.state == ArSeqWaiting && now >= deadline) ar_seq_timeout(&s);
    if (!allow || bytes || !audioUp()) return;
    const unsigned sz = ar_seq_next(&s, packet, sizeof(packet));
    if (sz) {
      pendingIsData = false;
      deadline = now + muyuaudio::kAnswerTimeoutMs;
      bytes = sz;
      (void)sendPending(now);
    }
  }

  void closeClocks() {
    if (dspLost || retired) ar_seq_abort(&clocks, ArSeqErrDspDown, 1);
    else ar_seq_stop(&clocks);
    setPhase(ClockDown, "releasing capture PRM votes");
  }

  void advanceControlGeneration() {
    // Cleanup, retries and a normal open may all share the client's epoch.
    tokenBase = 0x20000000u | ((tokenBase + 0x400u) & 0x0ffffc00u);
  }

  void openClocks() {
    advanceControlGeneration();
    unsigned count = 0;
    const ArStep *steps = ar_capture_clock_steps(&count);
    ar_seq_init(&clocks, steps, count, AR_PORT_APM, AR_PORT_PRM, tokenBase, &plan);
    prmReleased = 0;
    setPropU32("CapturePRMAccepted", 0u);
    setPropU32("CapturePRMReleased", 0u);
    setPhase(ClockUp, "requesting capture PRM votes");
  }

  // Replay only unacknowledged releases. Retrying a completed UNMAP could
  // release a handle that has already been reused.
  void cleanup(bool graphFirst) {
    advanceControlGeneration();
    unsigned count = 0;
    cleaningGraph = graphFirst;
    if (graphFirst) {
      const ArStep *steps = ar_capture_graph_steps(&count);
      ar_seq_init_cleanup(&graph, steps, count, AR_PORT_APM, AR_PORT_PRM, tokenBase + 0x200u, &plan, graphLeft.handle);
      graph.retry_undos = graphLeft.undoMask;
    } else {
      const ArStep *steps = ar_capture_clock_steps(&count);
      ar_seq_init_cleanup(&clocks, steps, count, AR_PORT_APM, AR_PORT_PRM, tokenBase, &plan, 0u);
      clocks.retry_undos = clocksLeft.undoMask;
    }
    setPhase(Cleanup, "clearing the unconfirmed state of the last capture");
  }

  void begin() {
    if (!gAudioLock) return;
    IOLockLock(gAudioLock);
    const bool beginNow = needsStartLocked();
    if (beginNow) {
      if (openedEpoch != epoch) midStreamRestarts = 0;
      openedEpoch = epoch;
      attempted = true;
      wantRecovery = false;
      frames = wr = rd = 0;
    }
    IOLockUnlock(gAudioLock);
    if (!beginNow) return;
    if (graphLeft.unknownMapping) {
      setPropStr("CaptureStartupPhase", "unconfirmed PCM mapping; awaiting DSP reconnect");
      return;
    }
    if (!muyupcm::preparePcmWindow()) {
      setPropStr("CaptureStartupPhase", "PCM mapping unavailable");
      return;
    }
    ar_mic_defaults(&plan);
    plan.buffer_phys = muyupcm::pcmIova + muyupcm::pcmDirectionBytes;
    plan.buffer_bytes = muyupcm::pcmDirectionBytes;
    if (graphLeft.uncertain() || clocksLeft.uncertain()) cleanup(graphLeft.uncertain());
    else openClocks();
  }

  void startGraph() {
    unsigned count = 0;
    const ArStep *steps = ar_capture_graph_steps(&count);
    ar_seq_init(&graph, steps, count, AR_PORT_APM, AR_PORT_PRM, tokenBase + 0x200u, &plan);
    streaming = false;
    pump = {};
    setPhase(Graph, "opening microphone and capture graphs");
  }

  void discardEarly() {
    if (!early.echo) return;
    ++earlyDiscarded;
    early = {};
  }

  void flushEarly(uint64_t now, bool nextInput) {
    if (!early.echo) return;
    // GLINK dispatch already owns the transport state lock. Do not call
    // linkBroken() or audioUp() from this receive path.
    if (early.echo != gEcho.ticket() || !streaming || !gAudioLock || dspLost ||
        early.session != openedEpoch || !gAudio.ready || (slaveBits() & MUYU_ADSP_SMP2P_FATAL)) {
      discardEarly();
      return;
    }
    const bool arrived = early.references != gEcho.stats.referenceFrames;
    const bool reset = early.resets != gEcho.stats.resets;
    const bool late = now - early.atMs > kHoldMs;
    if (!nextInput && !arrived && !reset && !late) return;
    const bool align = arrived && !reset && !late;
    const auto *signal = early.samples;
    if (align) {
      signal = gEcho.reduce(early.samples, kPeriodFrames, early.echo, uint32_t(now));
    } else {
      gEcho.forgetCapture();
    }
    IOLockLock(gAudioLock);
    if (want && !sleeping && !audioStopping() && epoch == openedEpoch && tap && tapClients &&
        readers.tap == early.consumer && early.echo == gEcho.ticket() && !mute && level) {
      audio_tap_write2(tap, signal, kPeriodFrames, tapGainQ15Locked(), 0, uint32_t(early.atMs));
      if (align) ++earlyAligned;
      else ++earlyLate;
    } else ++earlyDiscarded;
    IOLockUnlock(gAudioLock);
    early = {};
    gEcho.clearOutput();
  }

  void copyPeriod(const ArAnswer &answer) {
    const unsigned bytesCount = answer.data_bytes;
    const unsigned n = bytesCount / (kChannels * sizeof(int16_t));
    const auto target = issued[pump.last_slot];
    const auto arrival = nowMs();
    const uint32_t stampMs = uint32_t(arrival);
    // An acknowledged ticket can be valid for the raw stream yet too
    // late or out of order to correlate with speaker playback. A zero-byte
    // completion is a gap too. Keep the ordinary pump accounting intact.
    bool useEcho = (target.echo & 1u) && target.echo == gEcho.ticket();
    if (useEcho && (n != kPeriodFrames || answer.offset || !pump.slots ||
                    pump.last_slot != (pump.returned - 1u) % pump.slots ||
                    stampMs - pump.sent_ms[pump.last_slot] > 2u * kDepth * 5u)) {
      gEcho.reset();
      ++gEcho.stats.unavailable;
      useEcho = false;
    }
    flushEarly(arrival, true);
    if (!n || answer.offset > kPeriodBytes || bytesCount > kPeriodBytes - answer.offset) return;
    const unsigned offset = muyupcm::pcmDirectionBytes + pump.last_slot * kPeriodBytes + answer.offset;
    void *src = muyupcm::pcmAt(offset);
    muyupcm::dmaInvalidate(src, bytesCount);
    const auto *samples = static_cast<const int16_t *>(src);
    if (gCfg.micTest) {
      if (gCfg.micIsolate && !muyuaudio::MicIsolation::addWindow(steady, meter.frames(), samples, n))
        micTestInterrupted = true;
      if (!meter.add(samples, n)) micTestInterrupted = true;
      return;
    }
    if (!gAudioLock) return;
    // Correlate outside the audio lock. Only the optional tap can see
    // a reduced signal, and only if the same consumer still owns it.
    const bool hold = useEcho && gEcho.needsNextReference(target.echo, stampMs);
    const auto *filtered = useEcho && !hold ? gEcho.reduce(samples, n, target.echo, stampMs) : samples;
    IOLockLock(gAudioLock);
    if (want && !sleeping && !audioStopping() && epoch == openedEpoch) {
      if (tap && tapClients && readers.tap == target.tap) {
        if (hold && target.echo == gEcho.ticket() && !mute && level) {
          early.atMs = arrival;
          early.references = gEcho.stats.referenceFrames;
          early.resets = gEcho.stats.resets;
          early.echo = target.echo;
          early.consumer = target.tap;
          early.session = openedEpoch;
          memcpy(early.samples, samples, sizeof early.samples);
          ++earlyCount;
        } else {
          const auto *signal = target.echo == gEcho.ticket() ? filtered : samples;
          audio_tap_write2(tap, signal, n, tapGainQ15Locked(), mute ? 1 : 0, stampMs);
        }
      }
      if (clientWant && readers.hal == target.hal) {
        const unsigned discard = n > (kFifoFrames - frames) ? n - (kFifoFrames - frames) : 0u;
        if (discard) {
          rd = (rd + discard) % kFifoFrames;
          frames -= discard;
          dropped += discard;
        }
        const unsigned first = n < kFifoFrames - wr ? n : kFifoFrames - wr;
        if (mute || !level) {
          memset(fifo[wr], 0, first * sizeof(fifo[0]));
          if (n > first) memset(fifo, 0, (n - first) * sizeof(fifo[0]));
        } else {
          memcpy(fifo[wr], samples, first * sizeof(fifo[0]));
          if (n > first) memcpy(fifo, samples + first * kChannels, (n - first) * sizeof(fifo[0]));
        }
        wr = (wr + n) % kFifoFrames;
        frames += n;
      }
    }
    IOLockUnlock(gAudioLock);
    gEcho.clearOutput();
  }

  void publishStats() {
    // These counters span graph lifetimes. An odd snapshot marks a
    // publication in progress, including a partially updated dictionary.
    setPropU64("CaptureEchoSnapshot", ++echoSnapshot);
    setPropU64("CaptureEchoEarlyPeriods", earlyCount);
    setPropU64("CaptureEchoAlignedPeriods", earlyAligned);
    setPropU64("CaptureEchoLatePeriods", earlyLate);
    setPropU64("CaptureEchoDiscardedPeriods", earlyDiscarded);
    setPropU64("CaptureEchoPendingPeriods", early.echo ? 1u : 0u);
    setPropU64("CaptureEchoReferenceFrames", gEcho.stats.referenceFrames);
    setPropU64("CaptureEchoCandidateFrames", gEcho.stats.captureFrames);
    setPropU64("CaptureEchoReducedFrames", gEcho.stats.reducedFrames);
    setPropU64("CaptureEchoResets", gEcho.stats.resets);
    setPropU64("CaptureEchoMissingPeriods", gEcho.stats.unavailable);
    setPropU64("CaptureEchoBypassPeriods", gEcho.stats.bypassed);
    setPropU64("CaptureEchoSnapshot", ++echoSnapshot);
    setPropU32("CaptureReturnedPeriods", pump.returned);
    setPropU32("CaptureFirstReadBytes", firstBytes);
    setPropU32("CaptureFirstReadOffset", firstOffset);
    setPropU32("CaptureReadDonePayloadBytes", firstPayload);
    setPropU32("CaptureFirstShortPeriod", shortIndex);
    setPropU32("CaptureFirstShortBytes", shortBytes);
    setPropU32("CaptureInitialReadDepth", initialDepth);
    setPropU64("CaptureReturnedBytes", pump.returned_bytes);
    setPropU64("CaptureStereoFrames", pump.returned_bytes / (kChannels * sizeof(int16_t)));
    setPropU32("CaptureShortPeriods", pump.short_returns);
    setPropU32("CaptureEmptyPeriods", pump.zero_returns);
    setPropU32("CaptureStaleCompletions", pump.stale);
    setPropU32("CaptureDroppedFIFOFrames", dropped);
  }

  void disconnect(bool down) {
    discardEarly();
    gEcho.reset();
    if (gCfg.micTest && micTestStarted && !micTestDone) micTestInterrupted = true;
    wantRecovery = false;
    dspLost = down;
    if (down && active()) {
      retired = true;
      if (gAudioLock) {
        IOLockLock(gAudioLock);
        frames = wr = rd = 0;
        if (tap && tapClients) audio_tap_discard(tap);
        IOLockUnlock(gAudioLock);
      }
    }
    bytes = 0;
    due = 0;
    if (phase == Graph || (phase == Cleanup && cleaningGraph)) {
      ar_seq_abort(&graph, ArSeqErrDspDown, down);
      streaming = false;
    }
    if (phase == ClockUp || phase == ClockDown || (phase == Cleanup && !cleaningGraph)) {
      ar_seq_abort(&clocks, ArSeqErrDspDown, down);
    }
  }

  void reconnect() {
    dspLost = false;
    graphLeft.reset();
    clocksLeft.reset();
    muyucapture::captureHardwareOnDspReconnect(audioOwner());
    if (gAudioLock) {
      IOLockLock(gAudioLock);
      attempted = false;
      IOLockUnlock(gAudioLock);
    } else {
      attempted = false;
    }
  }

  void receive(const uint8_t *data, unsigned length) {
    if (!enabled()) return;
    // audioReceive services playback first, including valid WRITE_DONEs.
    if (early.echo) flushEarly(nowMs(), false);
    ArAnswer a{};
    const int kind = ar_parse(data, length, &a);
    if (phase == Graph && streaming && a.opcode == AR_OP_READ_DONE && a.src_domain == 2u && a.dst_domain == 3u &&
        a.dst_port == kDataPort && a.src_port == AR_IID_CAP_SHMEM) {
      if (bytes && pendingIsData && a.token == pump.ticket[ar_pump_staged_slot(&pump)]) {
        ++pump.stale;
        return;
      }
      const int done = ar_pump_done(&pump, &a);
      if (!done) return;
      if (kind != ArReadDone || done < 0) {
        streaming = false;
        ar_seq_abort(&graph, ArSeqErrAnswer, 0);
        return;
      }
      if (pump.returned == 1u) {
        firstBytes = a.data_bytes;
        firstOffset = a.offset;
        firstPayload = a.payload_bytes;
      }
      if (!shortIndex && a.data_bytes < kPeriodBytes) {
        shortIndex = pump.returned;
        shortBytes = a.data_bytes;
      }
      copyPeriod(a);
      return;
    }
    ArSeq *s = phase == Graph ? &graph
             : (phase == ClockUp || phase == ClockDown) ? &clocks
             : (phase == Cleanup ? (cleaningGraph ? &graph : &clocks) : nullptr);
    if (!bytes && s && s->state == ArSeqWaiting && a.dst_domain == 3u && a.dst_port == s->pending_port && a.token == s->pending_token) {
      const bool undo = s->pending_undo != 0;
      const unsigned step = undo ? s->undo_next : s->done;
      const int res = ar_seq_receive(s, data, length);
      if (s == &clocks && res != ArSeqIgnored) {
        setPropStr("CaptureLastPRMStep", ar_seq_step_name(s, int(step)));
        setPropU32("CaptureLastPRMStatus", s->last_status);
        if (res == ArSeqAdvanced) {
          if (undo) setPropU32("CapturePRMReleased", ++prmReleased);
          else setPropU32("CapturePRMAccepted", s->done);
        }
      }
    }
  }

  void runGraph(uint64_t now, bool allowCommand) {
    const bool wanted = stillWanted();
    bool justStarted = false;
    if (!wanted && graph.state == ArSeqIdle) ar_seq_abort(&graph, ArSeqErrAbort, 0);
    if (graph.state == ArSeqUp && !wanted && (!streaming || !pump.in_flight)) {
      ar_seq_stop(&graph);
      streaming = false;
    }
    sendStep(graph, now, allowCommand);
    if (graph.state == ArSeqUp && !streaming && wanted) {
      uint64_t addr = 0;
      if (ar_dsp_address(plan.buffer_phys, plan.stream_id, &addr) ||
          ar_pump_init_capture(&pump, addr, graph.handle, kDataPort, kSlots, kPeriodBytes, kDepth, 1500u)) {
        ar_seq_abort(&graph, ArSeqErrBuild, 0);
        return;
      }
      pump.token_base = nextReadToken;
      streaming = true;
      justStarted = true;
      firstBytes = firstOffset = firstPayload = shortIndex = shortBytes = initialDepth = 0;
      lastStats = 0;
      ++starts;
      if (gAudioLock) {
        IOLockLock(gAudioLock);
        audio_tap_discard(tap);
        refreshEchoLocked(true);
        IOLockUnlock(gAudioLock);
      }
      if (gCfg.micTest && !micTestStreaming) {
        micTestStreaming = true;
        micTestStopAt = now + 2000ULL;
      }
    }
    if (streaming && graph.state == ArSeqUp) {
      while (wanted && !bytes) {
        const int slot = ar_pump_free_slot(&pump);
        if (slot < 0) break;
        IOLockLock(gAudioLock);
        issued[slot] = readers;
        issued[slot].echo = gEcho.ticket();
        IOLockUnlock(gAudioLock);
        muyupcm::dmaInvalidate(muyupcm::pcmAt(muyupcm::pcmDirectionBytes + unsigned(slot) * kPeriodBytes), kPeriodBytes);
        const unsigned n = ar_pump_write(&pump, packet, sizeof(packet), uint32_t(now));
        if (!n) {
          streaming = false;
          ar_seq_abort(&graph, ArSeqErrBuild, 0);
          break;
        }
        pendingIsData = true;
        deadline = now + pump.late_ms;
        nextReadToken = ar_pump_next_token(&pump);
        bytes = n;
        // A concurrent stop can cancel the staged slot even when sendPending
        // consumed the packet. Do not refill using the old wanted snapshot.
        if (!sendPending(now) || !pump.busy[slot]) break;
        if (justStarted) initialDepth = pump.in_flight;
      }
      if (streaming && ar_pump_check(&pump, uint32_t(now))) {
        streaming = false;
        ar_seq_abort(&graph, ArSeqErrTimeout, 0);
      }
      // Issue the initial reads before IORegistry allocation or console I/O.
      // A staged request held by GLINK has not actually reached the DSP.
      if (justStarted) {
        setPropU32("CaptureGraphStarts", starts);
        setPropU32("CaptureDSPHandle", graph.handle);
        if (streaming) {
          setPropStr("CaptureStartupPhase", "streaming");
          say("capture stream running handle=%#x starts=%u", graph.handle, starts);
        }
      }
      if (!lastStats || now - lastStats >= 1000ULL) {
        publishStats();
        lastStats = now;
      }
    }
    if (graph.state == ArSeqDown || graph.state == ArSeqFailed) {
      discardEarly();
      lastGraphUndoErr = graph.undo_errors;
      if (gCfg.micTest && (graph.error || graph.undo_errors || !micTestStopping)) micTestInterrupted = true;
      if (graph.error && graph.error != ArSeqErrAbort) publishFailure(graph);
      graphLeft.record(graph);
      if (graph.state == ArSeqFailed && !gCfg.micTest && !graphLeft.unknownMapping && !dspLost && stillWanted() && midStreamRestarts < 3u) {
        wantRecovery = true;
      }
      if (graph.state == ArSeqDown) setPropU32("CaptureGraphStops", ++stops);
      publishStats();
      streaming = false;
      startJob(false);
    }
  }

  bool testComplete() const {
    return micTestStreaming && !micTestInterrupted && !meter.overflow &&
        !pump.errors && !pump.short_returns && !dropped && !lastClockUndoErr && !lastGraphUndoErr &&
        !graphLeft.uncertain() && !clocksLeft.uncertain() && starts == micPass + 1u && stops == starts &&
        meter.frames() >= 2u * 48000u && pump.returned_bytes == meter.frames() * kChannels * sizeof(int16_t);
  }

  void publishMicTest(bool complete) {
    const auto pcm = meter.combined();
    // One line per channel fits the 254-byte console limit. Keep the old
    // summary in scalar units for readers that predate stereo reporting.
    for (unsigned i = 0; i < kChannels; ++i) {
      const auto &c = meter.channel[i];
      say("muyu mic-test: ch=%c epoch=%u frames=%llu nonzero=%llu sum=%lld squares=%llu peak=%u clipped=%llu rms=%u stamp=%llu",
          i ? 'R' : 'L', openedEpoch, (unsigned long long)c.frames, (unsigned long long)c.nonzero,
          (long long)c.sum, (unsigned long long)c.squares, c.peak, (unsigned long long)c.clipped,
          muyuaudio::StereoMeter::rms(c), (unsigned long long)micTestStamp);
    }
    say("muyu mic-test: stereo epoch=%u stereo_frames=%llu samples=%llu identical=%llu product=%lld signal=%s "
        "short=%u empty=%u complete=%u stamp=%llu",
        openedEpoch, (unsigned long long)meter.frames(), (unsigned long long)pcm.frames,
        (unsigned long long)meter.identical, (long long)meter.product, meter.signal(),
        pump.short_returns, pump.zero_returns, unsigned(complete), (unsigned long long)micTestStamp);
    setPropU32("CaptureTestComplete", unsigned(complete));
    setPropStr("CaptureTestSignal", meter.signal());
    setPropU64("CaptureTestStereoFrames", meter.frames());
    setPropU32("CaptureTestLeftRMS", muyuaudio::StereoMeter::rms(meter.channel[0]));
    setPropU32("CaptureTestRightRMS", muyuaudio::StereoMeter::rms(meter.channel[1]));
    const uint64_t meanSq = pcm.frames ? pcm.squares / pcm.frames : 0ULL;
    say("muyu mic-test: DONE returned=%u errors=%u dropped=%u frames=%llu nonzero=%llu peak=%u clipped=%llu "
        "meanSq=%llu clkUndo=%u graphUndo=%u epoch=%u stamp=%llu",
        pump.returned, pump.errors, dropped, (unsigned long long)pcm.frames,
        (unsigned long long)pcm.nonzero, pcm.peak, (unsigned long long)pcm.clipped, (unsigned long long)meanSq,
        lastClockUndoErr, lastGraphUndoErr, openedEpoch, (unsigned long long)micTestStamp);
  }

  void finishTestWindow(uint64_t now) {
    const bool complete = testComplete();
    say("muyu mic-transport: pass=%u epoch=%u initial=%u first=%u offset=%u returned=%u bytes=%llu short=%u "
        "firstShort=%u shortBytes=%u empty=%u stale=%u errors=%u complete=%u stamp=%llu",
        micPass, openedEpoch, initialDepth, firstBytes, firstOffset, pump.returned,
        (unsigned long long)pump.returned_bytes, pump.short_returns, shortIndex, shortBytes,
        pump.zero_returns, pump.stale, pump.errors, unsigned(complete), (unsigned long long)micTestStamp);
    if (!micPass) publishMicTest(complete);  // Preserve the legacy single-window log and its units.
    if (gCfg.micIsolate) {
      const bool valid = complete && isolation.record(micPass, steady);
      say("muyu mic-isolation: pass=%u epoch=%u valid=%u acL=%u acR=%u stamp=%llu clipped=%u copied=%u",
          micPass, openedEpoch, unsigned(valid), isolation.ac[micPass][0], isolation.ac[micPass][1],
          (unsigned long long)micTestStamp, unsigned(isolation.clipped), unsigned(isolation.copied));
      if (valid && micPass < 2u) {
        // Wait for the graph, codec and clocks to be completely down. A new
        // epoch prevents any completion from the previous test being reused.
        ++micPass;
        micTestStarted = micTestStopping = micTestStreaming = false;
        micTestStartAt = now + 250u;
        micTestStopAt = 0;
        return;
      }
      setPropU32("CaptureIsolationWindows", isolation.windows);
      setPropU32("CaptureIsolationResult", isolation.result());
      setPropU32("CaptureAMIC1LeftAC", isolation.ac[1][0]);
      setPropU32("CaptureAMIC1RightAC", isolation.ac[1][1]);
      setPropU32("CaptureAMIC5LeftAC", isolation.ac[2][0]);
      setPropU32("CaptureAMIC5RightAC", isolation.ac[2][1]);
      say("muyu mic-isolation: windows=%u result=%u", isolation.windows, unsigned(isolation.result()));
    }
    micTestDone = true;
  }

  void runMicTest(uint64_t now) {
    if (!gCfg.micTest || micTestDone) return;
    if (gAudioLock) {
      IOLockLock(gAudioLock);
      if (!micTestArmed) testSleepSeq = sleepReqSeq;
      const bool stop = sleeping || sleepReqSeq != testSleepSeq || audioStopping();
      IOLockUnlock(gAudioLock);
      if (stop || (micTestArmed && (dspLost || !gAudio.ready || linkBroken() || (slaveBits() & MUYU_ADSP_SMP2P_FATAL)))) {
        micTestInterrupted = true;
        micTestStopAt = now;
        if (!micTestStarted) {
          micTestDone = true;
          if (gCfg.micIsolate) setPropU32("CaptureIsolationResult", muyuaudio::MicIsolation::Incomplete);
          return;
        }
      }
    }
    if (!micTestArmed && gAudio.ready && !linkBroken() && !(slaveBits() & MUYU_ADSP_SMP2P_FATAL)) {
      micTestArmed = true;
      micTestStartAt = now + 5000ULL;
      say("muyu mic-test: SPF ready, starting capture in 5s");
    }
    if (micTestArmed && !micTestStarted && now >= micTestStartAt) {
      micTestStarted = true;
      micTestStamp = nowUs(nullptr);
      meter = {};
      steady = {};
      micTestStopAt = now + 30000ULL; // Bound setup even if the graph never starts.
      if (gAudioLock) {
        IOLockLock(gAudioLock);
        requestLocked(true);
        IOLockUnlock(gAudioLock);
      }
      say("muyu mic-test: requesting capture");
    }
    if (micTestStarted && !micTestStopping && micTestStopAt && now >= micTestStopAt) {
      micTestStopping = true;
      if (gAudioLock) {
        IOLockLock(gAudioLock);
        requestLocked(false);
        IOLockUnlock(gAudioLock);
      }
      const auto pcm = meter.combined();
      say("muyu mic-test: stopping capture streaming=%u returned=%u errors=%u frames=%llu nonzero=%llu",
          unsigned(micTestStreaming), pump.returned, pump.errors, (unsigned long long)pcm.frames,
          (unsigned long long)pcm.nonzero);
    }
    if (micTestStopping && phase == Idle) finishTestWindow(now);
  }

  void tick(bool allowCommand) {
    if (!enabled()) return;
    initIfNeeded();
    if (gAudio.ready) wasReady = true;
    const uint64_t now = nowMs();
    if (early.echo) flushEarly(now, false);

    if (gCfg.coreAudioMic && !readyPublished && gAudio.ready && !linkBroken() && !(slaveBits() & MUYU_ADSP_SMP2P_FATAL)) {
      readyPublished = true;
      if (hardwareAvailable) {
        audioReady(2u);
        say("audio CoreAudio capture transport ready");
      }
    }

    runMicTest(now);

    bool isSleeping = false;
    uint32_t reqSleepSeq = 0;
    if (gAudioLock) {
      IOLockLock(gAudioLock);
      isSleeping = sleeping;
      reqSleepSeq = sleepReqSeq;
      IOLockUnlock(gAudioLock);
    }

    if ((wasReady && !gAudio.ready) || linkBroken() || (slaveBits() & MUYU_ADSP_SMP2P_FATAL)) {
      if (phase != Idle && !dspLost) disconnect(true);
    }

    if (phase == Idle) {
      if (gAudioLock && sleepAckSeq != reqSleepSeq) {
        IOLockLock(gAudioLock);
        if (isSleeping && (graphLeft.uncertain() || clocksLeft.uncertain())) sleepDrainUnsafe = true;
        sleepAckSeq = reqSleepSeq;
        IOLockUnlock(gAudioLock);
      }
      if (!isSleeping && !audioStopping() && usable()) begin();
      return;
    }

    if (!sendPending(now) && bytes) return;

    switch (phase) {
      case Idle:
        return;
      case Cleanup: {
        ArSeq &s = cleaningGraph ? graph : clocks;
        sendStep(s, now, allowCommand);
        if (s.state != ArSeqDown && s.state != ArSeqFailed) return;
        muyuaudio::GraphLeftovers &left = cleaningGraph ? graphLeft : clocksLeft;
        left.record(s);
        say("capture %s cleanup %s undoErr=%u timeouts=%u", cleaningGraph ? "graph" : "clock",
            left.uncertain() ? "unconfirmed" : "done", s.undo_errors, s.timeouts);
        if (left.uncertain() || !stillWanted()) {
          enterIdle();
          return;
        }
        if (cleaningGraph && clocksLeft.uncertain()) cleanup(false);
        else openClocks();
        return;
      }
      case ClockUp:
        if (!stillWanted() && clocks.state == ArSeqIdle) ar_seq_abort(&clocks, ArSeqErrAbort, 0);
        sendStep(clocks, now, allowCommand);
        if (clocks.state == ArSeqUp) {
          if (stillWanted()) startJob(true);
          else closeClocks();
        } else if (clocks.state == ArSeqFailed) {
          lastClockUndoErr = clocks.undo_errors;
          if (clocks.error != ArSeqErrAbort) publishFailure(clocks);
          clocksLeft.record(clocks);
          if (!gCfg.micTest && !dspLost && stillWanted() && midStreamRestarts < 3u) wantRecovery = true;
          enterIdle();
        }
        return;
      case HardwareOn: {
        void *const owner = audioOwner();
        auto action = muyucapture::captureHardwareOn;
        if (gCfg.micTest && gCfg.micIsolate) {
          if (micPass == 1u) action = muyucapture::captureTestAmic1;
          if (micPass == 2u) action = muyucapture::captureTestAmic5;
        }
        if (!stillWanted() && !muyucapture::hasHardwareAction(action)) {
          closeClocks();
          return;
        }
        const int rc = muyucapture::runHardwareAction(action, owner);
        if (rc != ArLocalPending) {
          setPropU32("CaptureHardwareOnResult", uint32_t(rc));
          if (rc && gCfg.micTest) {
            micTestInterrupted = true;
            micTestStopAt = now ? now : 1u;
          }
          if (!rc && stillWanted()) {
            startGraph();
          } else {
            if (rc && !gCfg.micTest && rc != -19 && !dspLost && stillWanted() && midStreamRestarts < 3u) wantRecovery = true;
            startJob(false);
          }
        }
        return;
      }
      case Graph:
        runGraph(now, allowCommand);
        return;
      case HardwareOff: {
        void *const owner = audioOwner();
        const int rc = muyucapture::runHardwareAction(muyucapture::captureHardwareOff, owner);
        if (rc != ArLocalPending) {
          setPropU32("CaptureHardwareOffResult", uint32_t(rc));
          if (rc && gCfg.micTest) micTestInterrupted = true;
          // Holding the LPASS PRM votes protects nothing here; the next open runs codec bring-up from scratch.
          if (rc) say("capture hardware stop returned %d; releasing capture PRM votes", rc);
          closeClocks();
        }
        return;
      }
      case ClockDown:
        sendStep(clocks, now, allowCommand);
        if (clocks.state == ArSeqDown || clocks.state == ArSeqFailed) {
          lastClockUndoErr = clocks.undo_errors;
          clocksLeft.record(clocks);
          if (clocksLeft.uncertain()) publishFailure(clocks);
          enterIdle();
        }
        return;
    }
  }

  void requestStopFromThread() {
    if (gAudioLock) {
      IOLockLock(gAudioLock);
      requestLocked(false);
      sleepBoundaryLocked(true);
      IOLockUnlock(gAudioLock);
    }
    tick(true);
  }

  void abortOnShutdown() {
    discardEarly();
    gEcho.reset();
    if (phase == Idle) return;
    wantRecovery = false;
    streaming = false;
    bytes = 0;
    due = 0;
    if (phase == Graph || (phase == Cleanup && cleaningGraph)) ar_seq_abort(&graph, ArSeqErrDspDown, 1);
    muyucapture::cancelHardwareJobs();
    (void)muyucapture::captureHardwareOff(audioOwner());
    if (phase == ClockUp || phase == ClockDown || phase == HardwareOn || phase == HardwareOff ||
        (phase == Cleanup && !cleaningGraph)) {
      ar_seq_abort(&clocks, ArSeqErrDspDown, 1);
    }
    enterIdle();
  }
} capture;
