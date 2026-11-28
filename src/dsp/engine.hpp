// Pedal Suite — serial pedalboard engine
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

#include <hdsp/db.hpp>
#include <stomp/modules/modules.hpp>

#include "dsp/controls.hpp"
#include "dsp/module_map.hpp"
#include "module_ids.hpp"

namespace pedal {

class Engine {
public:
  void prepare(float sampleRate) noexcept {
    sr_ = sampleRate > 0.0f ? sampleRate : 48000.0f;
    smooth_ = 1.0f - std::exp(-1.0f / (0.01f * sr_));
    slotSmooth_ = 1.0f - std::exp(-1.0f / (0.004f * sr_));
    for (int s = 0; s < kSlotCount; ++s) preparedType_[s] = -1;
    revision_ = 0;
    tuner_.prepare(sr_);
    reset();
  }

  // Modules are prepared lazily when a slot first selects them. This keeps
  // idle/small boards cheap and leaves room for large amp, cab and NAM models.
  void setControls(const Controls& c, uint64_t revision = 0) noexcept {
    if (revision != 0 && revision == revision_) return;
    revision_ = revision;
    powerTarget_ = c.power ? 1.0f : 0.0f;
    sync_ = c.sync;
    if (c.bpm > 1.0f) bpm_ = c.bpm;
    hostTempo_ = c.hostTempo;
    inputTarget_ = hdsp::dbToGain(c.inputDb);
    outputTarget_ = hdsp::dbToGain(c.outputDb);
    int namRank = 0;
    int cabRank = 0;
    for (int i = 0; i < kSlotCount; ++i) {
      const bool isNam = c.slot[i].type == static_cast<int>(ModuleId::Nam);
      namActive_[i] = isNam && namRank < kMaxNamSlots;
      if (isNam) ++namRank;
      const bool isCab = c.slot[i].type == static_cast<int>(ModuleId::Cab);
      cabActive_[i] =
          isCab && !c.slot[i].bypass && cabRank < kMaxCabSlots;
      if (isCab && !c.slot[i].bypass) ++cabRank;
    }
    for (int i = 0; i < kSlotCount; ++i) {
      const int type = c.slot[i].type;
      const bool isNam = type == static_cast<int>(ModuleId::Nam);
      const bool allowed = !isNam || namActive_[i];
      if (type != preparedType_[i] && allowed) {
        prepareSlot(i, type);
        preparedType_[i] = type;
        // New module: start the mix and gain at their targets instead of
        // ramping from the previous module's settings.
        slotMix_[i] = slotMixTarget_[i] = std::clamp(c.slot[i].mix, 0.0f, 1.0f);
        slotGain_[i] = slotGainTarget_[i] = hdsp::dbToGain(c.slot[i].gainDb);
      }
      if (preparedType_[i] == static_cast<int>(ModuleId::Nam) && !isNam) {
        nam_[i].clearModel();
      }
      if (isNam && !namActive_[i]) nam_[i].clearModel();
      slot_[i] = c.slot[i];
      slotMixTarget_[i] = std::clamp(c.slot[i].mix, 0.0f, 1.0f);
      slotGainTarget_[i] = hdsp::dbToGain(c.slot[i].gainDb);
      // A bypassed pitch pedal still runs to keep its latency constant, but
      // its pitch controls must be frozen.  Otherwise changing Pitch while
      // bypassed changes the internal dry delay and scratches the signal.
      const ModuleId typeId = static_cast<ModuleId>(type);
      if (!(c.slot[i].bypass && freezeControlsWhenBypassed(typeId))) {
        setSlotControls(i, type, c.slot[i]);
      }
      if (isNam && namActive_[i]) {
        if (namPath_.empty()) {
          nam_[i].clearModel();
        } else {
          nam_[i].loadModel(namPath_);
        }
      }
    }
  }

  void setNamModel(const std::string& path) noexcept {
    if (path == namPath_) return;
    namPath_ = path;
    for (int i = 0; i < kSlotCount; ++i) {
      if (!namActive_[i]) continue;
      if (namPath_.empty()) {
        nam_[i].clearModel();
      } else {
        nam_[i].loadModel(namPath_);
      }
    }
  }

  int activeNamSlots() const noexcept {
    int count = 0;
    for (bool active : namActive_) count += active ? 1 : 0;
    return count;
  }

  bool namSlotActive(int slot) const noexcept {
    return slot >= 0 && slot < kSlotCount && namActive_[slot];
  }

  int activeCabSlots() const noexcept {
    int count = 0;
    for (bool active : cabActive_) count += active ? 1 : 0;
    return count;
  }

  bool cabSlotActive(int slot) const noexcept {
    return slot >= 0 && slot < kSlotCount && cabActive_[slot];
  }

  void setCabIr(const float* h, int taps) noexcept {
    for (auto& c : cab_) c.setIR(h, taps);
  }

  void process(float* left, float* right, int n, Meters& meters) noexcept {
    if (!left || !right || n <= 0) return;
    float inL = 0.0f, inR = 0.0f, outL = 0.0f, outR = 0.0f;

    for (int i = 0; i < n; ++i) {
      const float inSampleL = left[i], inSampleR = right[i];
      tuner_.process(inSampleL, inSampleR);
      float l = inSampleL * input_;
      float r = inSampleR * input_;
      const float dryL = l, dryR = r;
      for (int s = 0; s < kSlotCount; ++s) {
        const SlotControls& c = slot_[s];
        if (c.type == static_cast<int>(ModuleId::Off)) continue;
        const ModuleId id = static_cast<ModuleId>(c.type);
        if (id == ModuleId::Nam && !namActive_[s]) continue;
        if (id == ModuleId::Cab && !cabActive_[s]) continue;
        if (c.bypass) {
          // Keep pitch-latency slots running at mix 0.  Their dry output is
          // delayed by the same amount as the shifted path, so the footswitch
          // can engage or bypass without a timing jump.
          if (isPitchLatencyModule(id)) {
            processSlot(s, id, l, r, 0.0f);
          } else if (moduleHasTails(c.type)) {
            // Let delay and reverb tails ring out with the input muted.
            float tailL = 0.0f, tailR = 0.0f;
            processSlot(s, id, tailL, tailR);
            l += tailL;
            r += tailR;
          }
          continue;
        }
        const float sl = l, sr = r;
        processSlot(s, id, l, r, -1.0f);
        // Smooth slot mix and gain per sample.  Applying them directly makes
        // every knob move a step discontinuity (a scratch), especially when a
        // pedal is bypassed and only the dry path is heard.
        slotMix_[s] += (slotMixTarget_[s] - slotMix_[s]) * slotSmooth_;
        slotGain_[s] += (slotGainTarget_[s] - slotGain_[s]) * slotSmooth_;
        l = sl + (l - sl) * slotMix_[s];
        r = sr + (r - sr) * slotMix_[s];
        l *= slotGain_[s];
        r *= slotGain_[s];
      }
      const float active = power_;
      l = dryL + active * (l - dryL);
      r = dryR + active * (r - dryR);
      l *= output_;
      r *= output_;
      left[i] = std::isfinite(l) ? l : 0.0f;
      right[i] = std::isfinite(r) ? r : 0.0f;
      inL = std::max(inL, std::fabs(inSampleL));
      inR = std::max(inR, std::fabs(inSampleR));
      outL = std::max(outL, std::fabs(left[i]));
      outR = std::max(outR, std::fabs(right[i]));

      input_ += (inputTarget_ - input_) * smooth_;
      output_ += (outputTarget_ - output_) * smooth_;
      power_ += (powerTarget_ - power_) * smooth_;
    }

    meters.bpm = hostTempo_ ? bpm_ : 120.0f;
    meters.hostTempo = hostTempo_;
    meters.inPeakLDb = hdsp::gainToDb(inL);
    meters.inPeakRDb = hdsp::gainToDb(inR);
    meters.inPeakDb = std::max(meters.inPeakLDb, meters.inPeakRDb);
    meters.outPeakLDb = hdsp::gainToDb(outL);
    meters.outPeakRDb = hdsp::gainToDb(outR);
    meters.outPeakDb = std::max(meters.outPeakLDb, meters.outPeakRDb);
    for (int s = 0; s < kSlotCount; ++s) {
      meters.slotGrDb[s] = 0.0f;
      const SlotControls& c = slot_[s];
      if (c.bypass) continue;
      switch (static_cast<ModuleId>(c.type)) {
        case ModuleId::FetComp:
          meters.slotGrDb[s] = fetComp_[s].gainReductionDb();
          break;
        case ModuleId::OptoComp:
          meters.slotGrDb[s] = optoComp_[s].gainReductionDb();
          break;
        case ModuleId::NoiseGate:
          meters.slotGrDb[s] = noiseGate_[s].gainReductionDb();
          break;
        case ModuleId::TightGate:
          meters.slotGrDb[s] = tightGate_[s].gainReductionDb();
          break;
        case ModuleId::PrecisionDrive:
          meters.slotGrDb[s] = precisionDrive_[s].gainReductionDb();
          break;
        default:
          break;
      }
    }
  }

  const stomp::modules::Tuner& tuner() const noexcept { return tuner_; }

  void reset() noexcept {
    for (auto& boost : boost_) boost.reset();
    for (auto& drive : drive_) drive.reset();
    for (auto& p : treble_) p.reset();
    for (auto& p : overdrive_) p.reset();
    for (auto& p : blues_) p.reset();
    for (auto& p : distortion_) p.reset();
    for (auto& p : rat_) p.reset();
    for (auto& p : bigFuzz_) p.reset();
    for (auto& p : fuzzFace_) p.reset();
    for (auto& p : toneBender_) p.reset();
    for (auto& p : bassDrive_) p.reset();
    for (auto& p : bassFuzz_) p.reset();
    for (auto& p : whammy_) p.reset();
    for (auto& p : drop_) p.reset();
    for (auto& p : retune_) p.reset();
    for (auto& p : chorus_) p.reset();
    for (auto& p : flanger_) p.reset();
    for (auto& p : phaser_) p.reset();
    for (auto& p : tremolo_) p.reset();
    for (auto& p : analogDelay_) p.reset();
    for (auto& p : springReverb_) p.reset();
    for (auto& p : bassChorus_) p.reset();
    for (auto& p : vibrato_) p.reset();
    for (auto& p : octave_) p.reset();
    for (auto& p : tapeEcho_) p.reset();
    for (auto& p : digitalDelay_) p.reset();
    for (auto& p : pingPong_) p.reset();
    for (auto& p : plateReverb_) p.reset();
    for (auto& p : roomReverb_) p.reset();
    for (auto& p : fetComp_) p.reset();
    for (auto& p : optoComp_) p.reset();
    for (auto& p : envFilter_) p.reset();
    for (auto& p : autoWah_) p.reset();
    for (auto& p : noiseGate_) p.reset();
    for (auto& p : tightGate_) p.reset();
    for (auto& p : eq3_) p.reset();
    for (auto& p : bassEq_) p.reset();
    for (auto& p : loFi_) p.reset();
    for (auto& p : tapeSat_) p.reset();
    for (auto& p : precisionDrive_) p.reset();
    for (auto& p : wah_) p.reset();
    for (auto& p : laser_) p.reset();
    for (auto& p : cab_) p.reset();
    for (auto& p : nam_) p.reset();
    input_ = inputTarget_;
    output_ = outputTarget_;
    power_ = powerTarget_;
  }

  int latencySamples() const noexcept {
    int latency = 0;
    for (int s = 0; s < kSlotCount; ++s) {
      const SlotControls& c = slot_[s];
      const ModuleId id = static_cast<ModuleId>(c.type);
      // Pitch slots stay in the signal path even when bypassed (at mix 0) so
      // the reported latency must stay with them.  This stops the host from
      // re-aligning the track every time a footswitch is pressed.
      if (id == ModuleId::Whammy) {
        latency += whammy_[s].latencySamples();
        continue;
      }
      if (id == ModuleId::Drop) {
        latency += drop_[s].latencySamples();
        continue;
      }
      if (id == ModuleId::Retune) {
        latency += retune_[s].latencySamples();
        continue;
      }
      if (id == ModuleId::Laser) {
        latency += laser_[s].latencySamples();
        continue;
      }
      if (c.bypass) continue;
      switch (id) {
        case ModuleId::Nam:
          if (namActive_[s]) latency += nam_[s].latencySamples();
          break;
        case ModuleId::Cab:
          if (cabActive_[s]) latency += cab_[s].latencySamples();
          break;
        default:
          break;
      }
    }
    return latency;
  }

private:
  void prepareSlot(int s, int type) noexcept {
    switch (static_cast<ModuleId>(type)) {
      case ModuleId::Boost: boost_[s].prepare(sr_); break;
      case ModuleId::Drive808: drive_[s].prepare(sr_); break;
      case ModuleId::TrebleBoost: treble_[s].prepare(sr_); break;
      case ModuleId::Overdrive: overdrive_[s].prepare(sr_); break;
      case ModuleId::BluesDrive: blues_[s].prepare(sr_); break;
      case ModuleId::Distortion: distortion_[s].prepare(sr_); break;
      case ModuleId::Rat: rat_[s].prepare(sr_); break;
      case ModuleId::BigFuzz: bigFuzz_[s].prepare(sr_); break;
      case ModuleId::FuzzFace: fuzzFace_[s].prepare(sr_); break;
      case ModuleId::ToneBender: toneBender_[s].prepare(sr_); break;
      case ModuleId::BassDrive: bassDrive_[s].prepare(sr_); break;
      case ModuleId::BassFuzz: bassFuzz_[s].prepare(sr_); break;
      case ModuleId::Whammy: whammy_[s].prepare(sr_); break;
      case ModuleId::Drop: drop_[s].prepare(sr_); break;
      case ModuleId::Retune: retune_[s].prepare(sr_); break;
      case ModuleId::Chorus: chorus_[s].prepare(sr_); break;
      case ModuleId::Flanger: flanger_[s].prepare(sr_); break;
      case ModuleId::Phaser: phaser_[s].prepare(sr_); break;
      case ModuleId::Tremolo: tremolo_[s].prepare(sr_); break;
      case ModuleId::AnalogDelay: analogDelay_[s].prepare(sr_); break;
      case ModuleId::SpringReverb: springReverb_[s].prepare(sr_); break;
      case ModuleId::BassChorus: bassChorus_[s].prepare(sr_); break;
      case ModuleId::Vibrato: vibrato_[s].prepare(sr_); break;
      case ModuleId::Octave: octave_[s].prepare(sr_); break;
      case ModuleId::TapeEcho: tapeEcho_[s].prepare(sr_); break;
      case ModuleId::DigitalDelay: digitalDelay_[s].prepare(sr_); break;
      case ModuleId::PingPongDelay: pingPong_[s].prepare(sr_); break;
      case ModuleId::PlateReverb: plateReverb_[s].prepare(sr_); break;
      case ModuleId::RoomReverb: roomReverb_[s].prepare(sr_); break;
      case ModuleId::FetComp: fetComp_[s].prepare(sr_); break;
      case ModuleId::OptoComp: optoComp_[s].prepare(sr_); break;
      case ModuleId::EnvFilter: envFilter_[s].prepare(sr_); break;
      case ModuleId::AutoWah: autoWah_[s].prepare(sr_); break;
      case ModuleId::NoiseGate: noiseGate_[s].prepare(sr_); break;
      case ModuleId::TightGate: tightGate_[s].prepare(sr_); break;
      case ModuleId::Eq3: eq3_[s].prepare(sr_, 120.0f, 800.0f, 4000.0f); break;
      case ModuleId::BassEq: bassEq_[s].prepare(sr_); break;
      case ModuleId::LoFi: loFi_[s].prepare(sr_); break;
      case ModuleId::TapeSat: tapeSat_[s].prepare(sr_); break;
      case ModuleId::PrecisionDrive: precisionDrive_[s].prepare(sr_); break;
      case ModuleId::Wah: wah_[s].prepare(sr_); break;
      case ModuleId::Laser: laser_[s].prepare(sr_); break;
      case ModuleId::Cab: cab_[s].prepare(sr_); break;
      case ModuleId::Nam: nam_[s].prepare(sr_); break;
      default: break;
    }
  }

public:
  void setTempo(float bpm, bool valid) noexcept {
    bpm_ = (std::isfinite(bpm) && bpm > 1.0f) ? bpm : 120.0f;
    hostTempo_ = valid;
  }

private:
  // Delay pedals read musical divisions while the host supplies a tempo.
  float tempoTime(float knob) const noexcept {
    if (!sync_ || !hostTempo_) return knob;
    static constexpr float kDiv[9] = {0.25f, 1.0f / 3.0f, 0.5f, 2.0f / 3.0f,
                                      1.0f,  4.0f / 3.0f, 1.5f, 2.0f, 4.0f};
    const float bpm = bpm_ > 1.0f ? bpm_ : 120.0f;
    const int idx = static_cast<int>(
        std::lround(std::min(std::max(knob, 0.0f), 1.0f) * 8.0f));
    float ms = kDiv[idx] * 60000.0f / bpm;
    ms = std::min(std::max(ms, 20.0f), 1000.0f);
    return std::min(std::max((ms - 20.0f) / 980.0f, 0.0f), 1.0f);
  }

  void setSlotControls(int s, int type, const SlotControls& c) noexcept {
    switch (static_cast<ModuleId>(type)) {
      case ModuleId::Boost: boost_[s].setControls(boostControlsFrom(c)); break;
      case ModuleId::Drive808: drive_[s].setControls(drive808ControlsFrom(c)); break;
      case ModuleId::TrebleBoost: treble_[s].setControls(trebleBoostControlsFrom(c)); break;
      case ModuleId::Overdrive: overdrive_[s].setControls(overdriveControlsFrom(c)); break;
      case ModuleId::BluesDrive: blues_[s].setControls(bluesDriveControlsFrom(c)); break;
      case ModuleId::Distortion: distortion_[s].setControls(distortionControlsFrom(c)); break;
      case ModuleId::Rat: rat_[s].setControls(ratControlsFrom(c)); break;
      case ModuleId::BigFuzz: bigFuzz_[s].setControls(bigFuzzControlsFrom(c)); break;
      case ModuleId::FuzzFace: fuzzFace_[s].setControls(fuzzFaceControlsFrom(c)); break;
      case ModuleId::ToneBender: toneBender_[s].setControls(toneBenderControlsFrom(c)); break;
      case ModuleId::BassDrive: bassDrive_[s].setControls(bassDriveControlsFrom(c)); break;
      case ModuleId::BassFuzz: bassFuzz_[s].setControls(bassFuzzControlsFrom(c)); break;
      case ModuleId::Whammy:
        whammy_[s].setControls(whammyControlsFrom(c));
        whammy_[s].setBypassed(c.bypass);
        break;
      case ModuleId::Drop:
        drop_[s].setControls(dropControlsFrom(c));
        drop_[s].setBypassed(c.bypass);
        break;
      case ModuleId::Retune: retune_[s].setControls(retuneControlsFrom(c)); break;
      case ModuleId::Chorus: chorus_[s].setControls(chorusControlsFrom(c)); break;
      case ModuleId::Flanger: flanger_[s].setControls(flangerControlsFrom(c)); break;
      case ModuleId::Phaser: phaser_[s].setControls(phaserControlsFrom(c)); break;
      case ModuleId::Tremolo: tremolo_[s].setControls(tremoloControlsFrom(c)); break;
      case ModuleId::AnalogDelay: {
        SlotControls t = c;
        t.c[0] = tempoTime(c.c[0]);
        analogDelay_[s].setControls(analogDelayControlsFrom(t));
      } break;
      case ModuleId::SpringReverb: springReverb_[s].setControls(springReverbControlsFrom(c)); break;
      case ModuleId::BassChorus: bassChorus_[s].setControls(bassChorusControlsFrom(c)); break;
      case ModuleId::Vibrato: vibrato_[s].setControls(vibratoControlsFrom(c)); break;
      case ModuleId::Octave: octave_[s].setControls(octaveControlsFrom(c)); break;
      case ModuleId::TapeEcho: tapeEcho_[s].setControls(tapeEchoControlsFrom(c)); break;
      case ModuleId::DigitalDelay: {
        SlotControls t = c;
        t.c[0] = tempoTime(c.c[0]);
        digitalDelay_[s].setControls(digitalDelayControlsFrom(t));
      } break;
      case ModuleId::PingPongDelay: {
        SlotControls t = c;
        t.c[0] = tempoTime(c.c[0]);
        pingPong_[s].setControls(pingPongControlsFrom(t));
      } break;
      case ModuleId::PlateReverb: plateReverb_[s].setControls(plateReverbControlsFrom(c)); break;
      case ModuleId::RoomReverb: roomReverb_[s].setControls(roomReverbControlsFrom(c)); break;
      case ModuleId::FetComp: fetComp_[s].setControls(fetCompControlsFrom(c)); break;
      case ModuleId::OptoComp: optoComp_[s].setControls(optoCompControlsFrom(c)); break;
      case ModuleId::EnvFilter: envFilter_[s].setControls(envFilterControlsFrom(c)); break;
      case ModuleId::AutoWah: autoWah_[s].setControls(autoWahControlsFrom(c)); break;
      case ModuleId::NoiseGate: noiseGate_[s].setControls(gateControlsFrom(c)); break;
      case ModuleId::TightGate: tightGate_[s].setControls(tightGateControlsFrom(c)); break;
      case ModuleId::Eq3: eq3_[s].setControls(eq3ControlsFrom(c)); break;
      case ModuleId::BassEq: bassEq_[s].setControls(eq3ControlsFrom(c)); break;
      case ModuleId::LoFi: loFi_[s].setControls(loFiControlsFrom(c)); break;
      case ModuleId::TapeSat: tapeSat_[s].setControls(tapeSatControlsFrom(c)); break;
      case ModuleId::PrecisionDrive: precisionDrive_[s].setControls(precisionDriveControlsFrom(c)); break;
      case ModuleId::Wah: wah_[s].setControls(wahControlsFrom(c)); break;
      case ModuleId::Laser: laser_[s].setControls(laserControlsFrom(c)); break;
      case ModuleId::Cab: cab_[s].setControls(cabControlsFrom(c)); break;
      case ModuleId::Nam: nam_[s].setControls(namControlsFrom(c)); break;
      default: break;
    }
  }

  static bool isPitchLatencyModule(ModuleId id) noexcept {
    return id == ModuleId::Whammy || id == ModuleId::Drop ||
           id == ModuleId::Retune || id == ModuleId::Laser;
  }

  // Only the pedals whose internal dry delay moves with the pitch control need
  // their knobs frozen while bypassed.  The Whammy and Drop keep a fixed dry
  // delay, so their controls can update live.
  static bool freezeControlsWhenBypassed(ModuleId id) noexcept {
    return id == ModuleId::Retune || id == ModuleId::Laser;
  }

  inline void processSlot(int s, ModuleId id, float& l, float& r,
                          float mixOverride) noexcept {
    switch (id) {
      case ModuleId::Whammy:
        whammy_[s].process(l, r, mixOverride);
        break;
      case ModuleId::Drop:
        drop_[s].process(l, r, mixOverride);
        break;
      case ModuleId::Retune:
        retune_[s].process(l, r, mixOverride);
        break;
      case ModuleId::Laser:
        laser_[s].process(l, r, mixOverride);
        break;
      default:
        processSlot(s, id, l, r);
        break;
    }
  }

  inline void processSlot(int s, ModuleId id, float& l, float& r) noexcept {
    switch (id) {
      case ModuleId::Boost: boost_[s].process(l, r); break;
      case ModuleId::Drive808: drive_[s].process(l, r); break;
      case ModuleId::TrebleBoost: treble_[s].process(l, r); break;
      case ModuleId::Overdrive: overdrive_[s].process(l, r); break;
      case ModuleId::BluesDrive: blues_[s].process(l, r); break;
      case ModuleId::Distortion: distortion_[s].process(l, r); break;
      case ModuleId::Rat: rat_[s].process(l, r); break;
      case ModuleId::BigFuzz: bigFuzz_[s].process(l, r); break;
      case ModuleId::FuzzFace: fuzzFace_[s].process(l, r); break;
      case ModuleId::ToneBender: toneBender_[s].process(l, r); break;
      case ModuleId::BassDrive: bassDrive_[s].process(l, r); break;
      case ModuleId::BassFuzz: bassFuzz_[s].process(l, r); break;
      case ModuleId::Whammy: whammy_[s].process(l, r); break;
      case ModuleId::Drop: drop_[s].process(l, r); break;
      case ModuleId::Retune: retune_[s].process(l, r); break;
      case ModuleId::Chorus: chorus_[s].process(l, r); break;
      case ModuleId::Flanger: flanger_[s].process(l, r); break;
      case ModuleId::Phaser: phaser_[s].process(l, r); break;
      case ModuleId::Tremolo: tremolo_[s].process(l, r); break;
      case ModuleId::AnalogDelay: analogDelay_[s].process(l, r); break;
      case ModuleId::SpringReverb: springReverb_[s].process(l, r); break;
      case ModuleId::BassChorus: bassChorus_[s].process(l, r); break;
      case ModuleId::Vibrato: vibrato_[s].process(l, r); break;
      case ModuleId::Octave: octave_[s].process(l, r); break;
      case ModuleId::TapeEcho: tapeEcho_[s].process(l, r); break;
      case ModuleId::DigitalDelay: digitalDelay_[s].process(l, r); break;
      case ModuleId::PingPongDelay: pingPong_[s].process(l, r); break;
      case ModuleId::PlateReverb: plateReverb_[s].process(l, r); break;
      case ModuleId::RoomReverb: roomReverb_[s].process(l, r); break;
      case ModuleId::FetComp: fetComp_[s].process(l, r); break;
      case ModuleId::OptoComp: optoComp_[s].process(l, r); break;
      case ModuleId::EnvFilter: envFilter_[s].process(l, r); break;
      case ModuleId::AutoWah: autoWah_[s].process(l, r); break;
      case ModuleId::NoiseGate: noiseGate_[s].process(l, r); break;
      case ModuleId::TightGate: tightGate_[s].process(l, r); break;
      case ModuleId::Eq3: eq3_[s].process(l, r); break;
      case ModuleId::BassEq: bassEq_[s].process(l, r); break;
      case ModuleId::LoFi: loFi_[s].process(l, r); break;
      case ModuleId::TapeSat: tapeSat_[s].process(l, r); break;
      case ModuleId::PrecisionDrive: precisionDrive_[s].process(l, r); break;
      case ModuleId::Wah: wah_[s].process(l, r); break;
      case ModuleId::Laser: laser_[s].process(l, r); break;
      case ModuleId::Cab: cab_[s].process(l, r); break;
      case ModuleId::Nam: nam_[s].process(l, r); break;
      default: break;
    }
  }

private:
  float sr_ = 48000.0f;
  float smooth_ = 0.01f;
  float slotSmooth_ = 0.005f;
  float slotMix_[kSlotCount] = {};
  float slotGain_[kSlotCount] = {};
  float slotMixTarget_[kSlotCount] = {};
  float slotGainTarget_[kSlotCount] = {1.0f, 1.0f, 1.0f, 1.0f,
                                       1.0f, 1.0f, 1.0f, 1.0f};
  float input_ = 1.0f, output_ = 1.0f, power_ = 1.0f;
  float inputTarget_ = 1.0f, outputTarget_ = 1.0f, powerTarget_ = 1.0f;
  bool sync_ = true, hostTempo_ = false;
  float bpm_ = 120.0f;
  SlotControls slot_[kSlotCount];
  int preparedType_[kSlotCount] = {-1, -1, -1, -1, -1, -1, -1, -1};
  uint64_t revision_ = 0;
  stomp::modules::Boost boost_[kSlotCount];
  stomp::modules::Drive808 drive_[kSlotCount];
  stomp::modules::TrebleBoost treble_[kSlotCount];
  stomp::modules::Overdrive overdrive_[kSlotCount];
  stomp::modules::BluesDrive blues_[kSlotCount];
  stomp::modules::Distortion distortion_[kSlotCount];
  stomp::modules::Rat rat_[kSlotCount];
  stomp::modules::BigFuzz bigFuzz_[kSlotCount];
  stomp::modules::FuzzFace fuzzFace_[kSlotCount];
  stomp::modules::ToneBender toneBender_[kSlotCount];
  stomp::modules::BassDrive bassDrive_[kSlotCount];
  stomp::modules::BassFuzz bassFuzz_[kSlotCount];
  stomp::modules::Whammy whammy_[kSlotCount];
  stomp::modules::Drop drop_[kSlotCount];
  stomp::modules::Retune retune_[kSlotCount];
  stomp::modules::Chorus chorus_[kSlotCount];
  stomp::modules::Flanger flanger_[kSlotCount];
  stomp::modules::Phaser phaser_[kSlotCount];
  stomp::modules::Tremolo tremolo_[kSlotCount];
  stomp::modules::AnalogDelay analogDelay_[kSlotCount];
  stomp::modules::SpringReverb springReverb_[kSlotCount];
  stomp::modules::BassChorus bassChorus_[kSlotCount];
  stomp::modules::Vibrato vibrato_[kSlotCount];
  stomp::modules::Octave octave_[kSlotCount];
  stomp::modules::TapeEcho tapeEcho_[kSlotCount];
  stomp::modules::DigitalDelay digitalDelay_[kSlotCount];
  stomp::modules::PingPongDelay pingPong_[kSlotCount];
  stomp::modules::PlateReverb plateReverb_[kSlotCount];
  stomp::modules::RoomReverb roomReverb_[kSlotCount];
  stomp::modules::FetComp fetComp_[kSlotCount];
  stomp::modules::OptoComp optoComp_[kSlotCount];
  stomp::modules::EnvFilter envFilter_[kSlotCount];
  stomp::modules::AutoWah autoWah_[kSlotCount];
  stomp::modules::NoiseGate noiseGate_[kSlotCount];
  stomp::modules::TightGate tightGate_[kSlotCount];
  stomp::modules::Eq3 eq3_[kSlotCount];
  stomp::modules::BassEq bassEq_[kSlotCount];
  stomp::modules::LoFi loFi_[kSlotCount];
  stomp::modules::TapeSat tapeSat_[kSlotCount];
  stomp::modules::PrecisionDrive precisionDrive_[kSlotCount];
  stomp::modules::Wah wah_[kSlotCount];
  stomp::modules::Laser laser_[kSlotCount];
  stomp::modules::Cabinet cab_[kSlotCount];
  stomp::modules::NamAmpPedal nam_[kSlotCount];
  bool namActive_[kSlotCount] = {};
  bool cabActive_[kSlotCount] = {};
  std::string namPath_;
  stomp::modules::Tuner tuner_;
};

} // namespace pedal
