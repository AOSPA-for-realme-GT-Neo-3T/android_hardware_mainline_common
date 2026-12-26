/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "MainlineAudio_Main"

#include <cstdlib>
#include <ctime>
#include <string>
#include <vector>

#include <Log.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <core-impl/ChildInterface.h>
#include <core-impl/Module.h>
#ifdef MAINLINE_AUDIO_WITH_BLUETOOTH
#include <BluetoothAudioProviderFactory.h>
#include <core-impl/Configuration.h>
#endif

#include "MainlineConfig.h"
#include "ModuleMainline.h"
#include "Properties.h"
#include "alsa/AlsaError.h"

using aidl::android::hardware::audio::core::ChildInterface;
using aidl::android::hardware::audio::core::Module;
using aidl::android::hardware::audio::core::mainline::MainlineConfig;
using aidl::android::hardware::audio::core::mainline::ModuleMainline;
using aidl::android::hardware::audio::core::mainline::Properties;

namespace {

constexpr int kBinderThreadPoolSize = 16;

// Registers `module` as android.hardware.audio.core.IModule/<instance>.
bool RegisterModule(const std::shared_ptr<Module>& module, const std::string& instance,
                    std::vector<ChildInterface<Module>>* keep_alive) {
    if (module == nullptr) {
        LOG(ERROR) << "no module instance for " << instance;
        return false;
    }
    ChildInterface<Module> child;
    child = module;
    const std::string fqn = std::string(Module::descriptor) + "/" + instance;
    if (const binder_status_t status = AServiceManager_addService(child.getBinder(), fqn.c_str());
        status != STATUS_OK) {
        LOG(ERROR) << "failed to register " << fqn << ": " << status;
        return false;
    }
    LOG(INFO) << "registered " << fqn;
    keep_alive->push_back(std::move(child));
    return true;
}

// Instantiates one of the example HAL's software modules (r_submix,
// bluetooth). These have no hardware dependency.
void RegisterExampleModule(Module::Type type, const std::string& instance,
                           std::vector<ChildInterface<Module>>* keep_alive) {
    // Passing no configuration at all, rather than an empty one: Module only
    // falls back to the built-in configuration of its type when it is null.
    // The single argument createInstance() hands out an empty one instead,
    // which leaves the module without a single port.
    std::shared_ptr<Module> module = Module::createInstance(type, nullptr);
    if (module == nullptr) {
        LOG(ERROR) << "failed to create the " << instance << " module";
        return;
    }
    RegisterModule(module, instance, keep_alive);
}

#ifdef MAINLINE_AUDIO_WITH_BLUETOOTH
// Registers android.hardware.bluetooth.audio.IBluetoothAudioProviderFactory/default
// if createIBluetoothAudioProviderFactory() inside android.hardware.bluetooth.audio-impl
// did not (for example on ROMs that stub it out). Must run before Bluetooth starts.
std::shared_ptr<::aidl::android::hardware::bluetooth::audio::BluetoothAudioProviderFactory>
RegisterBluetoothAudioProviderFactory() {
    using ::aidl::android::hardware::bluetooth::audio::BluetoothAudioProviderFactory;
    const std::string fqn =
            std::string(BluetoothAudioProviderFactory::descriptor) + "/default";
    if (AIBinder* existing = AServiceManager_checkService(fqn.c_str()); existing != nullptr) {
        AIBinder_decStrong(existing);
        LOG(INFO) << fqn << " already registered";
        return nullptr;
    }
    auto factory = ::ndk::SharedRefBase::make<BluetoothAudioProviderFactory>();
    if (const binder_status_t status =
                AServiceManager_addService(factory->asBinder().get(), fqn.c_str());
        status != STATUS_OK) {
        LOG(ERROR) << "failed to register " << fqn << ": " << status;
        return nullptr;
    }
    LOG(INFO) << "registered " << fqn;
    return factory;
}

// Starts from the example HAL's Bluetooth configuration (A2DP, Hearing Aid,
// LE Audio) and appends BT SCO (HFP software) ports and routes when missing.
// DevicePortProxy resamples 8/16 kHz links to/from its fixed 32 kHz mix rate.
std::unique_ptr<Module::Configuration> BuildBluetoothConfiguration() {
    using aidl::android::hardware::audio::core::AudioRoute;
    using aidl::android::media::audio::common::AudioChannelLayout;
    using aidl::android::media::audio::common::AudioDeviceDescription;
    using aidl::android::media::audio::common::AudioDeviceType;
    using aidl::android::media::audio::common::AudioFormatType;
    using aidl::android::media::audio::common::AudioIoFlags;
    using aidl::android::media::audio::common::AudioPort;
    using aidl::android::media::audio::common::AudioPortDeviceExt;
    using aidl::android::media::audio::common::AudioPortExt;
    using aidl::android::media::audio::common::AudioPortMixExt;
    using aidl::android::media::audio::common::AudioProfile;
    using aidl::android::media::audio::common::PcmType;

    auto config = aidl::android::hardware::audio::core::internal::getConfiguration(
            Module::Type::BLUETOOTH);
    if (!config) return nullptr;

    for (const auto& port : config->ports) {
        if (port.ext.getTag() == AudioPortExt::device &&
            port.ext.get<AudioPortExt::device>().device.type.connection ==
                    AudioDeviceDescription::CONNECTION_BT_SCO) {
            return config;
        }
    }

    auto makeScoProfile = [](std::vector<int32_t> rates) {
        AudioProfile profile;
        profile.format.type = AudioFormatType::PCM;
        profile.format.pcm = PcmType::INT_16_BIT;
        profile.channelMasks.push_back(AudioChannelLayout::make<AudioChannelLayout::layoutMask>(
                AudioChannelLayout::LAYOUT_MONO));
        profile.sampleRates = std::move(rates);
        return profile;
    };
    const std::vector<AudioProfile> deviceProfiles = {makeScoProfile({8000, 16000, 32000})};
    const std::vector<AudioProfile> mixProfiles = {makeScoProfile({32000})};

    auto makeDevicePort = [&](const std::string& name, AudioDeviceType type, bool isInput) {
        AudioPortDeviceExt devExt;
        devExt.device.type.type = type;
        devExt.device.type.connection = AudioDeviceDescription::CONNECTION_BT_SCO;
        AudioPort port;
        port.id = config->nextPortId++;
        port.name = name;
        port.flags = isInput ? AudioIoFlags::make<AudioIoFlags::input>(0)
                             : AudioIoFlags::make<AudioIoFlags::output>(0);
        port.ext = AudioPortExt::make<AudioPortExt::device>(std::move(devExt));
        port.profiles = deviceProfiles;
        config->connectedProfiles[port.id] = deviceProfiles;
        config->ports.push_back(port);
        return port.id;
    };
    auto makeMixPort = [&](const std::string& name, bool isInput) {
        AudioPortMixExt mixExt;
        mixExt.maxOpenStreamCount = 1;
        mixExt.maxActiveStreamCount = 1;
        AudioPort port;
        port.id = config->nextPortId++;
        port.name = name;
        port.flags = isInput ? AudioIoFlags::make<AudioIoFlags::input>(0)
                             : AudioIoFlags::make<AudioIoFlags::output>(0);
        port.ext = AudioPortExt::make<AudioPortExt::mix>(std::move(mixExt));
        port.profiles = mixProfiles;
        config->ports.push_back(port);
        return port.id;
    };
    auto addRoute = [&](int32_t sourceId, int32_t sinkId) {
        AudioRoute route;
        route.sourcePortIds = {sourceId};
        route.sinkPortId = sinkId;
        config->routes.push_back(std::move(route));
    };

    const int32_t scoOut = makeDevicePort("BT SCO", AudioDeviceType::OUT_DEVICE, false);
    const int32_t scoOutHeadset =
            makeDevicePort("BT SCO Headset", AudioDeviceType::OUT_HEADSET, false);
    const int32_t scoOutCarKit =
            makeDevicePort("BT SCO Car Kit", AudioDeviceType::OUT_CARKIT, false);
    const int32_t scoInHeadset =
            makeDevicePort("BT SCO Headset Mic", AudioDeviceType::IN_HEADSET, true);

    const int32_t hfpOutMix = makeMixPort("hfp output", false);
    const int32_t hfpInMix = makeMixPort("hfp input", true);

    addRoute(hfpOutMix, scoOut);
    addRoute(hfpOutMix, scoOutHeadset);
    addRoute(hfpOutMix, scoOutCarKit);
    addRoute(scoInHeadset, hfpInMix);

    return config;
}
#endif

}  // namespace

int main() {
    // The example HAL's stream implementation uses std::rand() for the
    // internal command cookie.
    std::srand(static_cast<unsigned int>(std::time(nullptr)));

    const Properties properties = Properties::Load();
    ::android::base::SetMinimumLogSeverity(properties.verbose_logging ? ::android::base::VERBOSE
                                                                      : ::android::base::DEBUG);
    LOG(INFO) << "Mainline audio HAL starting";

    ABinderProcess_setThreadPoolMaxThreadCount(kBinderThreadPoolSize);
    ABinderProcess_startThreadPool();

    aidl::android::hardware::audio::core::mainline::alsa::InstallAlsaErrorHandler();

    // IConfig/default
    auto config = ndk::SharedRefBase::make<MainlineConfig>();
    const std::string config_fqn = std::string(MainlineConfig::descriptor) + "/default";
    if (const binder_status_t status =
                AServiceManager_addService(config->asBinder().get(), config_fqn.c_str());
        status != STATUS_OK) {
        LOG(ERROR) << "failed to register " << config_fqn << ": " << status;
    } else {
        LOG(INFO) << "registered " << config_fqn;
    }

    // IModule/default: the alsa-lib backed module. Discovery happens here, so
    // the sound cards must already exist when the HAL starts.
    std::vector<ChildInterface<Module>> modules;
    RegisterModule(ModuleMainline::Create(properties), "default", &modules);

    // Software modules reused from the example HAL.
    RegisterExampleModule(Module::Type::R_SUBMIX, "r_submix", &modules);
#ifdef MAINLINE_AUDIO_WITH_BLUETOOTH
    RegisterModule(Module::createInstance(Module::Type::BLUETOOTH, BuildBluetoothConfiguration()),
                   "bluetooth", &modules);
    auto bt_audio_provider_factory = RegisterBluetoothAudioProviderFactory();
    (void)bt_audio_provider_factory;
#endif

    LOG(INFO) << "Mainline audio HAL ready with " << modules.size() << " module(s)";
    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;  // Not reached.
}
