// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <alsa/asoundlib.h>
#include <android-base/logging.h>
#include <android-base/properties.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "alsa/AlsaCard.h"

namespace aidl::android::hardware::audio::core::mainline {

// spartan hostless DSP voice path. No PCM samples enter userspace.
// Opens CS-Voice duplex automatically in AudioMode::IN_CALL, defaults output to
// the top earpiece TFA9874 (0x34), switches dynamically to dual stereo speakers
// when requested by AudioPolicyManager, and mutes only TX mic switches so the
// downlink stays alive.
class HostlessVoice {
  public:
    ~HostlessVoice() { Mode(false); }

    void Mode(bool call) {
        std::lock_guard lock(lifecycle_);
        if (!call) {
            stop_ = true;
            wake_.notify_all();
            if (worker_.joinable()) worker_.join();
            return;
        }
        if (worker_.joinable() ||
            ::android::base::GetProperty("ro.product.device", "") != "spartan")
            return;
        // Default each new call to earpiece until routing explicitly selects speaker.
        speaker_ = false;
        stop_ = false;
        worker_ = std::thread([this] { Run(); });
    }

    void SetSpeaker(bool speaker) {
        const bool prev = speaker_.exchange(speaker);
        if (prev == speaker) return;
        std::lock_guard lock(route_);
        if (ctl_ && !stop_) ApplyOutputRouteLocked(speaker);
        wake_.notify_all();
    }

    void Mute(bool mute) {
        const bool prev = muted_.exchange(mute);
        if (prev == mute) return;
        std::lock_guard lock(route_);
        if (ctl_ && !stop_) ApplyMicMuteLocked(mute);
        wake_.notify_all();
    }

  private:
    struct Change {
        snd_ctl_elem_value_t* saved;
        snd_ctl_elem_value_t* applied;
    };

    static bool SetControlRaw(snd_ctl_t* ctl, const char* name, const char* value,
                              std::vector<Change>* log) {
        snd_ctl_elem_info_t* info;
        snd_ctl_elem_info_alloca(&info);
        snd_ctl_elem_info_set_interface(info, SND_CTL_ELEM_IFACE_MIXER);
        snd_ctl_elem_info_set_name(info, name);
        if (snd_ctl_elem_info(ctl, info) < 0 || snd_ctl_elem_info_get_count(info) != 1)
            return false;
        snd_ctl_elem_value_t *old = nullptr, *next = nullptr;
        if (snd_ctl_elem_value_malloc(&old) < 0) return false;
        snd_ctl_elem_value_set_interface(old, SND_CTL_ELEM_IFACE_MIXER);
        snd_ctl_elem_value_set_name(old, name);
        if (snd_ctl_elem_read(ctl, old) < 0 || snd_ctl_elem_value_malloc(&next) < 0) {
            snd_ctl_elem_value_free(old);
            return false;
        }
        snd_ctl_elem_value_copy(next, old);
        bool ok = false;
        const auto type = snd_ctl_elem_info_get_type(info);
        if (type == SND_CTL_ELEM_TYPE_BOOLEAN) {
            if (std::string(value) == "1" || std::string(value) == "0") {
                snd_ctl_elem_value_set_boolean(next, 0, value[0] == '1' ? 1 : 0);
                ok = true;
            }
        } else if (type == SND_CTL_ELEM_TYPE_INTEGER) {
            char* end = nullptr;
            const long v = std::strtol(value, &end, 10);
            if (end && *end == '\0' && v >= snd_ctl_elem_info_get_min(info) &&
                v <= snd_ctl_elem_info_get_max(info)) {
                snd_ctl_elem_value_set_integer(next, 0, v);
                ok = true;
            }
        } else if (type == SND_CTL_ELEM_TYPE_ENUMERATED) {
            for (unsigned i = 0; i < snd_ctl_elem_info_get_items(info); ++i) {
                snd_ctl_elem_info_set_item(info, i);
                if (snd_ctl_elem_info(ctl, info) < 0) break;
                if (std::string(value) == snd_ctl_elem_info_get_item_name(info)) {
                    snd_ctl_elem_value_set_enumerated(next, 0, i);
                    ok = true;
                    break;
                }
            }
        }
        if (ok && !snd_ctl_elem_value_compare(old, next)) {
            snd_ctl_elem_value_free(old);
            snd_ctl_elem_value_free(next);
            return true;
        }
        if (ok && snd_ctl_elem_write(ctl, next) >= 0) {
            if (log) {
                log->push_back({old, next});
            } else {
                snd_ctl_elem_value_free(old);
                snd_ctl_elem_value_free(next);
            }
            return true;
        }
        snd_ctl_elem_value_free(old);
        snd_ctl_elem_value_free(next);
        return false;
    }

    bool Set(const char* name, const char* value) {
        return SetControlRaw(ctl_, name, value, &changes_);
    }

    void ApplyOutputRouteLocked(bool speaker) {
        // Optional property overrides allow live gain tuning without reflashing.
        const auto ep_atten =
                ::android::base::GetProperty("vendor.audio.mainline.earpiece_atten", "12");
        const auto ep_inlev =
                ::android::base::GetProperty("vendor.audio.mainline.earpiece_inlev", "0");
        const auto spk_atten =
                ::android::base::GetProperty("vendor.audio.mainline.speaker_atten", "6");
        const auto spk_inlev =
                ::android::base::GetProperty("vendor.audio.mainline.speaker_inlev", "0");
        if (speaker) {
            SetControlRaw(ctl_, "Top Speaker TDM Atten", spk_atten.c_str(), nullptr);
            SetControlRaw(ctl_, "Bottom Speaker TDM Atten", spk_atten.c_str(), nullptr);
            SetControlRaw(ctl_, "Top Speaker Input Atten", spk_inlev.c_str(), nullptr);
            SetControlRaw(ctl_, "Bottom Speaker Input Atten", spk_inlev.c_str(), nullptr);
            SetControlRaw(ctl_, "Top Speaker Amp Switch", "1", nullptr);
            SetControlRaw(ctl_, "Bottom Speaker Amp Switch", "1", nullptr);
            LOG(INFO) << "spartan voice output -> speaker (atten=" << spk_atten
                      << " inlev=" << spk_inlev << ")";
        } else {
            SetControlRaw(ctl_, "Bottom Speaker Amp Switch", "0", nullptr);
            SetControlRaw(ctl_, "Top Speaker TDM Atten", ep_atten.c_str(), nullptr);
            SetControlRaw(ctl_, "Top Speaker Input Atten", ep_inlev.c_str(), nullptr);
            SetControlRaw(ctl_, "Top Speaker Amp Switch", "1", nullptr);
            LOG(INFO) << "spartan voice output -> earpiece (atten=" << ep_atten
                      << " inlev=" << ep_inlev << ")";
        }
    }

    void ApplyMicMuteLocked(bool mute) {
        const char* val = mute ? "0" : "1";
        SetControlRaw(ctl_, "ADC1_MIXER Switch", val, nullptr);
        SetControlRaw(ctl_, "ADC4_MIXER Switch", val, nullptr);
        SetControlRaw(ctl_, "ADC1 Switch", val, nullptr);
        SetControlRaw(ctl_, "ADC4 Switch", val, nullptr);
        LOG(INFO) << "spartan voice mic mute=" << mute;
    }

    void RestoreSpeakerDefaultsLocked() {
        const auto spk_atten =
                ::android::base::GetProperty("vendor.audio.mainline.speaker_atten", "6");
        const auto spk_inlev =
                ::android::base::GetProperty("vendor.audio.mainline.speaker_inlev", "0");
        SetControlRaw(ctl_, "Top Speaker TDM Atten", spk_atten.c_str(), nullptr);
        SetControlRaw(ctl_, "Bottom Speaker TDM Atten", spk_atten.c_str(), nullptr);
        SetControlRaw(ctl_, "Top Speaker Input Atten", spk_inlev.c_str(), nullptr);
        SetControlRaw(ctl_, "Bottom Speaker Input Atten", spk_inlev.c_str(), nullptr);
        SetControlRaw(ctl_, "Top Speaker Amp Switch", "1", nullptr);
        SetControlRaw(ctl_, "Bottom Speaker Amp Switch", "1", nullptr);
    }

    void Close() {
        if (rx_) snd_pcm_close(rx_);
        if (tx_) snd_pcm_close(tx_);
        rx_ = tx_ = nullptr;
        if (ctl_) RestoreSpeakerDefaultsLocked();
        snd_ctl_elem_value_t* actual;
        snd_ctl_elem_value_alloca(&actual);
        while (!changes_.empty()) {
            const auto change = changes_.back();
            changes_.pop_back();
            snd_ctl_elem_value_copy(actual, change.applied);
            if (snd_ctl_elem_read(ctl_, actual) < 0 ||
                (!snd_ctl_elem_value_compare(actual, change.applied) &&
                 snd_ctl_elem_write(ctl_, change.saved) < 0))
                LOG(ERROR) << "Voice mixer restore failed";
            snd_ctl_elem_value_free(change.applied);
            snd_ctl_elem_value_free(change.saved);
        }
        if (ctl_) snd_ctl_close(ctl_);
        ctl_ = nullptr;
    }

    static bool Prepare(snd_pcm_t* pcm) {
        snd_pcm_hw_params_t* p;
        snd_pcm_hw_params_alloca(&p);
        return snd_pcm_hw_params_any(pcm, p) >= 0 &&
               snd_pcm_hw_params_set_access(pcm, p, SND_PCM_ACCESS_RW_INTERLEAVED) >= 0 &&
               snd_pcm_hw_params_set_format(pcm, p, SND_PCM_FORMAT_S16_LE) >= 0 &&
               snd_pcm_hw_params_set_channels(pcm, p, 1) >= 0 &&
               snd_pcm_hw_params_set_rate(pcm, p, 8000, 0) >= 0 &&
               snd_pcm_hw_params_set_period_size(pcm, p, 1024, 0) >= 0 &&
               snd_pcm_hw_params_set_periods(pcm, p, 2, 0) >= 0 && snd_pcm_hw_params(pcm, p) >= 0 &&
               snd_pcm_prepare(pcm) >= 0;
    }

    bool Open() {
        for (const auto& card : alsa::EnumerateCards()) {
            if (card.name != "SM8250-Spartan" || card.IsUsb()) continue;
            for (const auto& pcm : card.pcms) {
                if (!pcm.playback || !pcm.capture ||
                    (pcm.name.find("CS-Voice") == std::string::npos &&
                     pcm.id.find("CS-Voice") == std::string::npos &&
                     pcm.name.find("CS-VOICE") == std::string::npos))
                    continue;
                if (snd_ctl_open(&ctl_, card.CtlName().c_str(), SND_CTL_NONBLOCK) < 0) return false;
                static constexpr const char* kRoute[][2] = {
                        {"HDR34 MUX", "NO_HDR34"},
                        {"ADC4 MUX", "INP5"},
                        {"TX0 MODE", "ADC_NORMAL"},
                        {"TX3 MODE", "ADC_NORMAL"},
                        {"ADC1_MIXER Switch", "1"},
                        {"ADC4_MIXER Switch", "1"},
                        {"ADC1 Switch", "1"},
                        {"ADC4 Switch", "1"},
                        {"TX DEC0 MUX", "SWR_MIC"},
                        {"TX DEC1 MUX", "SWR_MIC"},
                        {"TX SMIC MUX0", "ADC0"},
                        {"TX SMIC MUX1", "ADC3"},
                        {"TX_AIF1_CAP Mixer DEC0", "1"},
                        {"TX_AIF1_CAP Mixer DEC1", "1"},
                        {"CS-Voice Capture Mixer TX_CODEC_DMA_TX_3", "1"},
                        {"TERT_MI2S_RX Voice Mixer CS-Voice", "1"},
                };
                for (const auto& setting : kRoute) {
                    if (!Set(setting[0], setting[1])) {
                        LOG(ERROR) << "Voice mixer unavailable " << setting[0];
                        return false;
                    }
                }
                ApplyOutputRouteLocked(speaker_);
                if (muted_) ApplyMicMuteLocked(true);
                if (!Allowed()) return false;
                const auto name = pcm.HwName();
                return snd_pcm_open(&tx_, name.c_str(), SND_PCM_STREAM_CAPTURE, SND_PCM_NONBLOCK) >=
                               0 &&
                       Allowed() &&
                       snd_pcm_open(&rx_, name.c_str(), SND_PCM_STREAM_PLAYBACK,
                                    SND_PCM_NONBLOCK) >= 0 &&
                       Prepare(tx_) && Prepare(rx_) && Allowed();
            }
        }
        return false;
    }

    bool Allowed() const {
        if (stop_) return false;
        return !::android::base::GetBoolProperty("vendor.audio.mainline.voice_disable", false);
    }

    void Run() {
        bool tried = false;
        while (!stop_) {
            std::unique_lock lock(route_);
            if (!Allowed()) {
                if (ctl_) Close();
                tried = false;
            } else if (!tried) {
                tried = true;
                if (!Open()) {
                    Close();
                    LOG(ERROR) << "spartan voice route failed";
                } else {
                    LOG(INFO) << "spartan voice route prepared";
                }
            }
            wake_.wait_for(lock, std::chrono::milliseconds(150));
        }
        std::lock_guard lock(route_);
        Close();
    }

    std::mutex lifecycle_, route_;
    std::condition_variable wake_;
    std::atomic<bool> stop_{true}, muted_{false}, speaker_{false};
    std::thread worker_;
    std::vector<Change> changes_;
    snd_ctl_t* ctl_ = nullptr;
    snd_pcm_t *tx_ = nullptr, *rx_ = nullptr;
};
}  // namespace aidl::android::hardware::audio::core::mainline
