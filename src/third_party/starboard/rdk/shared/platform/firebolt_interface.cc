//
// Copyright 2025 Comcast Cable Communications Management, LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
// SPDX-License-Identifier: Apache-2.0

#include "third_party/starboard/rdk/shared/platform/firebolt_interface.h"

#include "starboard/event.h"
#include "starboard/extension/accessibility.h"
#include "starboard/common/file.h"
#include "starboard/shared/starboard/media/mime_supportability_cache.h"

#include "third_party/starboard/rdk/shared/platform/firebolt_lifecycle.h"
#include "third_party/starboard/rdk/shared/platform/firebolt_utility.h"
#include "third_party/starboard/rdk/shared/application_rdk.h"
#include "third_party/starboard/rdk/shared/log_override.h"
#include "third_party/starboard/rdk/shared/time_zone_get_name.h"

#include <firebolt/firebolt.h>
#if defined(FIREBOLT_LEGACY_RPC_V1) && FIREBOLT_LEGACY_RPC_V1
#include <firebolt/gateway.h>
#endif

#include <chrono>
#include <cstring>
#include <math.h>

using namespace std::chrono_literals;
using ::starboard::MimeSupportabilityCache;

namespace third_party {
namespace starboard {
namespace rdk {
namespace shared {
namespace platform {

// FireboltDevice
std::optional<Resolution> FireboltInterface::FireboltDevice::video_resolution() {
  static const auto convert_resolution = [](const Firebolt::VideoOutput::VideoOutputResolution& resolution) {
    if (resolution.height >= 2160) {
      return Resolution(3840, 2160);
    }
    return Resolution(1920, 1080);
  };

  std::unique_lock<std::mutex> lock { mutex_ };
  if (video_resolution_.has_value()) {
    return video_resolution_;
  }

  auto &video_output = Firebolt::IFireboltAccessor::Instance().VideoOutputInterface();

  if (!did_subscribe_video_resolution_) {
    did_subscribe_video_resolution_ = true;
    lock.unlock();
    auto subscribe_result = video_output.subscribeOnResolutionChanged(
      [this](const Firebolt::VideoOutput::VideoOutputResolution& resolution) {
        SB_LOG(INFO) << "videoOutput.resolutionChanged, resolution = "
                     << resolution.width << 'x' << resolution.height;
        set_video_resolution(convert_resolution(resolution));
      });
    lock.lock();
    if (!subscribe_result) {
      SB_LOG(ERROR) << "videoOutput.subscribeOnResolutionChanged() failed, error code = " << subscribe_result.error();
    } else {
      on_video_resolution_changed_id_ = *subscribe_result;
    }
  }
  lock.unlock();

  Resolution resolution(1920, 1080);

  auto output_resolution = video_output.resolution();
  if (!output_resolution) {
    SB_LOG(ERROR) << "videoOutput.resolution() failed, error code = " << output_resolution.error();
  } else {
    resolution = convert_resolution(*output_resolution);
  }

  lock.lock();
  if (video_resolution_.has_value()) {
    return video_resolution_;
  }
  video_resolution_ = resolution;
  lock.unlock();

  SB_LOG(INFO) << "Video resolution updated: " << resolution.width << 'x' << resolution.height;

  return resolution;
}

void FireboltInterface::FireboltDevice::set_video_resolution(Resolution resolution) {
  {
    std::unique_lock<std::mutex> lock { mutex_ };
    if (!did_subscribe_video_resolution_ || video_resolution_ == resolution) {
      return;
    }
    video_resolution_ = resolution;
  }
  SB_LOG(INFO) << "Video resolution updated: " << resolution.width << 'x' << resolution.height;
  if (Application::Get()) {
    SbEventSchedule([](void* data) {
      MimeSupportabilityCache::GetInstance()->ClearCachedMimeSupportabilities();
      Application::Get()->DisplayInfoChanged();
    }, nullptr, 0);
  }
}

std::optional<float> FireboltInterface::FireboltDevice::diagonal_size_in_inches() {
  std::unique_lock<std::mutex> lock { mutex_ };

  // lazy init
  if (!diagonal_size_in_inches_.has_value()) {
    // set default value
    diagonal_size_in_inches_.emplace(.0f);

    auto &display = Firebolt::IFireboltAccessor::Instance().DisplayInterface();
    lock.unlock();
    auto size = display.size();
    lock.lock();

    if (!size) {
      SB_LOG(ERROR) << "display.size() failed, error code = " << size.error();
      diagonal_size_in_inches_ = 0.f;
    } else {
      diagonal_size_in_inches_ = sqrtf(powf(static_cast<float>(size->width), 2.f) + powf(static_cast<float>(size->height), 2.f)) / 2.54f;
    }
  }

  return diagonal_size_in_inches_;
}

std::optional<HDRFormat> FireboltInterface::FireboltDevice::hdr() {
  std::unique_lock<std::mutex> lock { mutex_ };

  // lazy init
  if (!hdr_format_.has_value() && !on_hdr_format_changed_id_.has_value()) {
    static const auto convert_hdr_format = [](const Firebolt::Device::HDRFormat& format) {
      platform::HDRFormat hdr_format;
      hdr_format.hdr10 = format.hdr10;
      hdr_format.hdr10Plus = format.hdr10Plus;
      hdr_format.dolbyVision = format.dolbyVision;
      hdr_format.hlg = format.hlg;
      return hdr_format;
    };

    auto &device = Firebolt::IFireboltAccessor::Instance().DeviceInterface();

    // set default value
    hdr_format_.emplace(HDRFormat{ });

    // subscribe to notifications first
    lock.unlock();
    auto subscribe_result = device.subscribeOnHdrChanged([this](const Firebolt::Device::HDRFormat& format) {
      set_hdr_format(convert_hdr_format(format));
    });
    lock.lock();
    if (!subscribe_result)  {
      SB_LOG(ERROR) << "device.subscribeOnHdrChanged() failed, error code = " << subscribe_result.error();
    }
    else {
      on_hdr_format_changed_id_ = *subscribe_result;
    }

    // update the format
    lock.unlock();
    auto format = device.hdr();
    lock.lock();
    if (!format) {
      SB_LOG(ERROR) << "device.hdr() failed, error code = " << format.error();
    } else {
      hdr_format_ = convert_hdr_format(*format);
    }
  }

  return hdr_format_;
}

void FireboltInterface::FireboltDevice::set_hdr_format(HDRFormat hdr_format) {
  std::unique_lock<std::mutex> lock { mutex_ };
  hdr_format_ = hdr_format;
  lock.unlock();
  MimeSupportabilityCache::GetInstance()->ClearCachedMimeSupportabilities();
}

std::optional<bool> FireboltInterface::FireboltDevice::audio_configuration(
  int index,
  SbMediaAudioConfiguration* out_audio_configuration) {
  return {};
}

std::optional<std::string> FireboltInterface::FireboltDevice::brand_name() {
  return {};
}

std::optional<std::string> FireboltInterface::FireboltDevice::chipset() {
  return chipset_id_;
}

std::optional<std::string> FireboltInterface::FireboltDevice::device_type() {
  return device_type_;
}

std::optional<std::string> FireboltInterface::FireboltDevice::firmware_version() {
  return {};
}

std::optional<bool> FireboltInterface::FireboltDevice::is_disconnected() {
  std::unique_lock<std::mutex> lock { mutex_ };
  std::optional<bool> to_publish;

  if (!is_disconnected_.has_value() && !on_connected_changed_id_.has_value()) {
    auto &network = Firebolt::IFireboltAccessor::Instance().NetworkInterface();

    is_disconnected_ = false;

    lock.unlock();
    auto subscribe_result = network.subscribeOnConnectedChanged([this](bool connected) {
      set_is_disconnected(!connected);
    });
    lock.lock();
    if (!subscribe_result) {
      SB_LOG(ERROR) << "Network.OnConnectedChanged subscription failed; error code="
                    << subscribe_result.error();
    } else {
      on_connected_changed_id_ = *subscribe_result;
    }

    lock.unlock();
    auto connected = network.connected();
    lock.lock();
    if (!connected) {
      SB_LOG(ERROR) << "Initial network.connected() read failed; error code="
                    << connected.error();
    } else {
      is_disconnected_ = !*connected;
      // Assume "connected" when nothing was published yet, like the RDKServices
      // monitor did, so a disconnect already present at launch is reported.
      if (last_published_is_disconnected_.value_or(false) != *is_disconnected_) {
        last_published_is_disconnected_ = *is_disconnected_;
        to_publish = *is_disconnected_;
      }
    }
  }

  const auto result = is_disconnected_;
  lock.unlock();
  if (to_publish.has_value()) {
    publish_is_disconnected(*to_publish);
  }
  return result;
}

void FireboltInterface::FireboltDevice::resubscribe() {
  // Re-creates the subscription and publishes a change that happened while suspended.
  static_cast<void>(is_disconnected());
}

void FireboltInterface::FireboltDevice::set_is_disconnected(bool is_disconnected) {
  {
    std::unique_lock<std::mutex> lock { mutex_ };
    if (!on_connected_changed_id_.has_value()) {
      return;
    }
    is_disconnected_ = is_disconnected;
    if (last_published_is_disconnected_.value_or(false) == is_disconnected) {
      return;
    }
    last_published_is_disconnected_ = is_disconnected;
  }
  publish_is_disconnected(is_disconnected);
}

void FireboltInterface::FireboltDevice::publish_is_disconnected(bool is_disconnected) {
  if (is_disconnected) {
    Application::Get()->InjectOsNetworkDisconnectedEvent();
  } else {
    Application::Get()->InjectOsNetworkConnectedEvent();
  }
}

void FireboltInterface::FireboltDevice::init() {
  using namespace Firebolt::Device;

  auto &device = Firebolt::IFireboltAccessor::Instance().DeviceInterface();
  auto device_class = device.deviceClass();
  if (!device_class) {
    SB_LOG(ERROR) << "device.deviceClass() failed, error code = " << device_class.error();
  } else {
    switch(*device_class) {
      case DeviceClass::STB:
        device_type_ = "STB";
        break;
      case DeviceClass::TV:
        device_type_ = "TV";
        break;
      case DeviceClass::OTT:
        device_type_ = "OTT";
        break;
      default:
        break;
    }
  }

  auto chipset_id = device.chipsetId();
  if (!chipset_id) {
    SB_LOG(ERROR) << "device.chipsetId() failed, error code = " << chipset_id.error();
  } else {
    chipset_id_ = *chipset_id;
  }
}

void FireboltInterface::FireboltDevice::unsubscribe() {
  std::optional<uint64_t> on_hdr_format_changed_id;
  std::optional<uint64_t> on_video_resolution_changed_id;
  std::optional<uint64_t> on_connected_changed_id;
  {
    std::unique_lock<std::mutex> lock { mutex_ };
    on_hdr_format_changed_id = std::exchange(on_hdr_format_changed_id_, std::nullopt);
    hdr_format_.reset();
    diagonal_size_in_inches_.reset();
    on_video_resolution_changed_id = std::exchange(on_video_resolution_changed_id_, std::nullopt);
    did_subscribe_video_resolution_ = false;
    video_resolution_.reset();
    on_connected_changed_id = std::exchange(on_connected_changed_id_, std::nullopt);
    is_disconnected_.reset();
  }
  if (on_video_resolution_changed_id.has_value()) {
    auto &video_output = Firebolt::IFireboltAccessor::Instance().VideoOutputInterface();
    auto result = video_output.unsubscribe(*on_video_resolution_changed_id);
    if (!result) {
      SB_LOG(ERROR) << "Failed to unsubscribe from OnResolutionChanged, error code = " << result.error();
    }
  }
  auto &device = Firebolt::IFireboltAccessor::Instance().DeviceInterface();
  if (on_hdr_format_changed_id.has_value()) {
    auto result = device.unsubscribe(*on_hdr_format_changed_id);
    if (!result) {
      SB_LOG(ERROR) << "Failed to unsubscribe from OnHdrChanged, error code = " << result.error();
    }
  }

  if (on_connected_changed_id.has_value()) {
    auto &network = Firebolt::IFireboltAccessor::Instance().NetworkInterface();
    auto result = network.unsubscribe(*on_connected_changed_id);
    if (!result) {
      SB_LOG(ERROR) << "Network.OnConnectedChanged unsubscribe failed; error code="
                    << result.error();
    }
  }
}

// FireboltAdvertising
std::optional<Ifa> FireboltInterface::FireboltAdvertising::advertising_id() {
  static constexpr auto kAdvertisingCacheTTL = std::chrono::seconds(1);

  std::unique_lock<std::mutex> lock { mutex_ };
  const auto now = std::chrono::steady_clock::now();
  if (did_init_ && now < cache_expiration_tp_) {
    return cached_ifa_;
  }

  lock.unlock();

  auto &advertising = Firebolt::IFireboltAccessor::Instance().AdvertisingInterface();
  auto result = advertising.advertisingId();

  lock.lock();

  did_init_ = true;
  cache_expiration_tp_ = std::chrono::steady_clock::now() + kAdvertisingCacheTTL;

  if (!result) {
    SB_LOG(ERROR) << "advertising.advertisingId() failed, error code = " << result.error();
    return {};
  }

  cached_ifa_.emplace(Ifa{result->ifa, result->ifa_type, result->lmt});
  return cached_ifa_;
}

// FireboltTextToSpeech
std::optional<bool> FireboltInterface::FireboltTextToSpeech::cancel() {
  if (!is_available_.value_or(false))
    return { };

  std::unique_lock<std::mutex> lock { mutex_ };
  if (speech_id_.has_value()) {
    Firebolt::TextToSpeech::SpeechId speech_id = *std::exchange(speech_id_, std::nullopt);
    lock.unlock();
    auto result = Firebolt::IFireboltAccessor::Instance().TextToSpeechInterface().cancel(speech_id);
    if (!result) {
      SB_LOG(ERROR) << "tts.cancel() failed, error code = " << result.error();
      return false;
    }
  }
  return true;
}

std::optional<bool> FireboltInterface::FireboltTextToSpeech::speak(const std::string& text) {
  if (!is_available_.value_or(false))
    return { };

  auto &tts = Firebolt::IFireboltAccessor::Instance().TextToSpeechInterface();

  std::unique_lock<std::mutex> lock { mutex_ };
  if (!on_speech_complete_id_.has_value()) {
    using namespace Firebolt::TextToSpeech;
    on_speech_complete_id_ = -1u;
    lock.unlock();
    auto subscribe_result = tts.subscribeOnSpeechComplete([this](const SpeechIdEvent& speech_id_event) {
      std::unique_lock<std::mutex> lock { mutex_ };
      if (speech_id_.has_value() && *speech_id_ == speech_id_event.speechId) {
        speech_id_.reset();
      }
    });
    lock.lock();
    if (!subscribe_result)  {
      SB_LOG(ERROR) << "tts.subscribeOnSpeechComplete() failed, error code = " << subscribe_result.error();
    } else {
      on_speech_complete_id_ = *subscribe_result;
    }
  }

  lock.unlock();
  auto result = tts.speak(text);
  lock.lock();

  speech_id_.reset();
  if (!result) {
    SB_LOG(ERROR) << "tts.speak() failed, error code = " << result.error();
  }
  else if (result->ttsStatus == 0 && result->speechId >= 0) {
    speech_id_ = result->speechId;
  }
  return true;
}

std::optional<bool> FireboltInterface::FireboltTextToSpeech::is_available() {
  return is_available_;
}

std::optional<bool> FireboltInterface::FireboltTextToSpeech::is_enabled() {
  if (!is_available_.has_value())
    return { };

  std::unique_lock<std::mutex> lock { mutex_ };
  if (!is_enabled_.has_value()) {
    using namespace Firebolt::Accessibility;

    lock.unlock();

    bool is_enabled = false;
    auto &accessibility = Firebolt::IFireboltAccessor::Instance().AccessibilityInterface();
    auto subscribe_result = accessibility.subscribeOnVoiceGuidanceSettingsChanged([this](const VoiceGuidanceSettings& settings) {
      SB_LOG(INFO) << "accessibility.voiceGuidanceSettingsChanged, enabled = " << std::boolalpha << settings.enabled;
      set_is_enabled(settings.enabled);
    });
    if (!subscribe_result) {
      SB_LOG(ERROR) << "accessibility.subscribeOnVoiceGuidanceSettingsChanged() failed, error code = " << subscribe_result.error();
    }
    else {
      on_vg_settings_changed_id_ = *subscribe_result;
    }

    auto vg_settings  = accessibility.voiceGuidanceSettings();
    if (!vg_settings) {
      SB_LOG(ERROR) << "accessibility.voiceGuidanceSettings() failed, error code = " << vg_settings.error();
    }
    else {
      is_enabled = vg_settings->enabled;
    }

    lock.lock();

    if (!is_enabled_.has_value())
      is_enabled_ = is_enabled;
  }

  SB_DCHECK(is_enabled_.has_value());
  return is_enabled_;
}

void FireboltInterface::FireboltTextToSpeech::set_is_enabled(bool enabled) {
  std::unique_lock<std::mutex> lock { mutex_ };
  is_enabled_ = enabled;
}

void FireboltInterface::FireboltTextToSpeech::init() {
  auto &tts = Firebolt::IFireboltAccessor::Instance().TextToSpeechInterface();

  const char* locale_id = SbSystemGetLocaleId();
  auto result = tts.listVoices(locale_id ? locale_id : "en-US");
  if (!result) {
    SB_LOG(ERROR) << "tts.listVoices() failed, error code = " << result.error();
  }
  else {
    is_available_ = (result->ttsStatus == 0 && !result->voices.empty());
  }
}

void FireboltInterface::FireboltTextToSpeech::unsubscribe() {
  if (!is_available_.has_value())
    return;

  std::optional<uint64_t> on_vg_settings_changed_id, on_speech_complete_id;
  {
    std::unique_lock<std::mutex> lock { mutex_ };
    on_vg_settings_changed_id = std::exchange(on_vg_settings_changed_id_, std::nullopt);
    on_speech_complete_id = std::exchange(on_speech_complete_id_, std::nullopt);
    is_enabled_.reset();
    speech_id_.reset();
  }
  auto &accessibility = Firebolt::IFireboltAccessor::Instance().AccessibilityInterface();
  if (on_vg_settings_changed_id.has_value()) {
    auto result = accessibility.unsubscribe(*on_vg_settings_changed_id);
    if (!result) {
      SB_LOG(ERROR) << "Failed to unsubscribe from OnVoiceGuidanceSettingsChanged, error code = " << result.error();
    }
  }
  if (on_speech_complete_id.has_value() && *on_speech_complete_id != -1u) {
    auto result = accessibility.unsubscribe(*on_speech_complete_id);
    if (!result) {
      SB_LOG(ERROR) << "Failed to unsubscribe from OnSpeechComplete, error code = " << result.error();
    }
  }
}

// FireboltAccessibility
std::optional<bool> FireboltInterface::FireboltAccessibility::display_settings(SbAccessibilityDisplaySettings& out) {
  std::unique_lock<std::mutex> lock { mutex_ };
  lazy_init(lock);
  out.has_high_contrast_text_setting = true;
  out.is_high_contrast_text_enabled = is_high_contrast_text_enabled_;
  return true;
}

std::optional<bool> FireboltInterface::FireboltAccessibility::caption_settings(SbAccessibilityCaptionSettings& out) {
  std::unique_lock<std::mutex> lock { mutex_ };
  lazy_init(lock);
  out.supports_is_enabled = true;
  out.supports_set_enabled = false;
  out.is_enabled = is_cc_enabled_;
  return true;
}

void FireboltInterface::FireboltAccessibility::set_high_contrast_ui(bool enabled) {
  std::unique_lock<std::mutex> lock { mutex_ };
  is_high_contrast_text_enabled_ = enabled;
}

void FireboltInterface::FireboltAccessibility::set_cc_enabled(bool enabled) {
  std::unique_lock<std::mutex> lock { mutex_ };
  is_cc_enabled_ = enabled;
}

void FireboltInterface::FireboltAccessibility::unsubscribe() {
  std::optional<uint64_t> on_high_contrast_ui_changed_id, on_cc_settings_changed_id;
  {
    std::unique_lock<std::mutex> lock { mutex_ };
    on_high_contrast_ui_changed_id = std::exchange(on_high_contrast_ui_changed_id_, std::nullopt);
    on_cc_settings_changed_id = std::exchange(on_cc_settings_changed_id_, std::nullopt);
    did_init_ = false;
  }
  auto &accessibility = Firebolt::IFireboltAccessor::Instance().AccessibilityInterface();
  if (on_high_contrast_ui_changed_id.has_value()) {
    auto result = accessibility.unsubscribe(*on_high_contrast_ui_changed_id);
    if (!result) {
      SB_LOG(ERROR) << "Failed to unsubscribe from OnHighContrastUIChanged, error code = " << result.error();
    }
  }
  if (on_cc_settings_changed_id.has_value()) {
    auto result = accessibility.unsubscribe(*on_cc_settings_changed_id);
    if (!result) {
      SB_LOG(ERROR) << "Failed to unsubscribe from OnClosedCaptionsSettingsChanged, error code = " << result.error();
    }
  }
}

void FireboltInterface::FireboltAccessibility::lazy_init(std::unique_lock<std::mutex>& lock) {
  SB_DCHECK(lock.owns_lock());
  if (did_init_)
    return;
  did_init_ = true;

  bool high_contrast_text_enabled = false;
  bool cc_enabled = false;

  using namespace Firebolt::Accessibility;
  auto &accessibility = Firebolt::IFireboltAccessor::Instance().AccessibilityInterface();
  auto subscribe_result = accessibility.subscribeOnHighContrastUIChanged([this](bool enabled) {
    SB_LOG(INFO) << "accessibility.highContrastUIChanged, enabled = " << std::boolalpha << enabled;
    set_high_contrast_ui(enabled);
  });
  if (!subscribe_result) {
    SB_LOG(ERROR) << "accessibility.subscribeOnHighContrastUIChanged() failed, error code = "
                  << subscribe_result.error();
  } else {
    on_high_contrast_ui_changed_id_ = *subscribe_result;
    auto result = accessibility.highContrastUI();
    if (!result) {
      SB_LOG(ERROR) << "accessibility.highContrastUI() failed, error code = "
                    << result.error();
    } else {
      high_contrast_text_enabled = *result;
    }
  }

  subscribe_result = accessibility.subscribeOnClosedCaptionsSettingsChanged([this](const ClosedCaptionsSettings& settings) {
    SB_LOG(INFO) << "accessibility.closedCaptionsSettingsChanged, enabled = " << std::boolalpha << settings.enabled;
    set_cc_enabled(settings.enabled);
  });
  if (!subscribe_result)  {
    SB_LOG(ERROR) << "accessibility.subscribeOnClosedCaptionsSettingsChanged() failed, error code = "
                  << subscribe_result.error();
  } else {
    on_cc_settings_changed_id_ = *subscribe_result;
    auto result = accessibility.closedCaptionsSettings();
    if (!result) {
      SB_LOG(ERROR) << "accessibility.closedCaptionsSettings() failed, error code = "
                    << result.error();
    } else {
      cc_enabled = result->enabled;
    }
  }

  is_high_contrast_text_enabled_ = high_contrast_text_enabled;
  is_cc_enabled_ = cc_enabled;
}

// FireboltLocalization
std::optional<std::string> FireboltInterface::FireboltLocalization::time_zone() {
  std::unique_lock<std::mutex> lock { mutex_ };
  if (did_init_)
    return time_zone_;

  did_init_ = true;

  ::starboard::ScopedFile file("/etc/timezone", O_RDONLY);
  if (file.IsValid()) {
    char buffer[PATH_MAX];
    errno = 0;
    const int bytes_read = file.ReadAll(buffer, sizeof(buffer));
    if (bytes_read < 0 || errno != 0) {
      SB_LOG(ERROR) << "Failed to read /etc/timezone";
    } else {
      std::string name(buffer, bytes_read);
      const auto newline = name.find('\n');
      if (newline != std::string::npos)
        name.resize(newline);
      if (!name.empty() && name.back() == '\r')
        name.pop_back();
      if (bytes_read == PATH_MAX && newline == std::string::npos) {
        SB_LOG(ERROR) << "Timezone line in /etc/timezone fills PATH_MAX buffer";
      } else if (!name.empty()) {
        time_zone_ = std::move(name);
      }
    }
  } else {
    SB_LOG(INFO) << "Cannot open /etc/timezone";
  }

  auto& localization = Firebolt::IFireboltAccessor::Instance().LocalizationInterface();
  lock.unlock();
  auto result = localization.subscribeOnTimeZoneChanged(
      [this](const std::string& name) {
        {
          std::unique_lock<std::mutex> lock { mutex_ };
          if (time_zone_ == name)
            return;
          time_zone_ = name;
        }
        SbRdkSetTimeZoneChanged();
        if (auto* application = Application::Get())
          application->InjectDateTimeConfigurationChangedEvent();
      });
  lock.lock();

  if (!result) {
    SB_LOG(ERROR) << "localization.subscribeOnTimeZoneChanged() failed, error code = "
                  << result.error();
  } else {
    on_time_zone_changed_id_ = *result;
  }
  return time_zone_;
}

void FireboltInterface::FireboltLocalization::unsubscribe() {
  std::optional<uint64_t> id;
  {
    std::unique_lock<std::mutex> lock { mutex_ };
    did_init_ = false;
    id = std::exchange(on_time_zone_changed_id_, std::nullopt);
  }
  if (id.has_value()) {
    auto result = Firebolt::IFireboltAccessor::Instance()
                      .LocalizationInterface().unsubscribe(*id);
    if (!result) {
      SB_LOG(ERROR) << "Failed to unsubscribe from OnTimeZoneChanged, error code = "
                    << result.error();
    }
  }
}

FireboltInterface::FireboltInterface() = default;
FireboltInterface::~FireboltInterface() = default;

// static
bool FireboltInterface::is_available() {
  return !!getenv("FIREBOLT_ENDPOINT");
}

void FireboltInterface::lazy_init() {
  std::unique_lock<std::mutex> lock { mutex_ };
  if (connected_.has_value())
    return;

  const auto kConnectionTimeout = 3s;
  const char* kFireboltEndpoint = getenv("FIREBOLT_ENDPOINT");

  SB_DCHECK(kFireboltEndpoint && kFireboltEndpoint[0] != '\0');
  if (!kFireboltEndpoint || kFireboltEndpoint[0] == '\0') {
    connected_ = false;
    return;
  }

#if defined(FIREBOLT_LEGACY_RPC_V1) && FIREBOLT_LEGACY_RPC_V1
  const bool kEnableLegacyRPCv1 = ([]()->bool {
    if (const char* env = getenv("FIREBOLT_LEGACY_RPC_V1"); !!env) {
      return (0 == strncasecmp(env, "1", 1)) || (0 == strncasecmp(env, "true", 4));
    }
    return true;
  })();
#endif

  Firebolt::Config cfg { };
  cfg.wsUrl = kFireboltEndpoint;
#if defined(FIREBOLT_LEGACY_RPC_V1) && FIREBOLT_LEGACY_RPC_V1
  cfg.legacyRPCv1 = kEnableLegacyRPCv1;
#endif
#if !defined(COBALT_BUILD_TYPE_GOLD)
  cfg.log.level = Firebolt::LogLevel::Debug;
#endif

  const auto start_tp = std::chrono::steady_clock::now();

  auto rc = Firebolt::IFireboltAccessor::Instance().Connect(
    cfg, [this](const bool connected, const Firebolt::Error error) mutable {
      if (!connected) {
        SB_LOG(INFO) << "Firebolt client disconnected, code = " << error;
      }
      std::unique_lock<std::mutex> lock{mutex_};
      if (connected)
        connected_ = connected;
      else
        connected_.reset();  // reset the state to retry next time
      lock.unlock();
      cv_.notify_all();
    });

  switch (rc) {
    case Firebolt::Error::None:
      if (!cv_.wait_for(lock, kConnectionTimeout, [this](){ return connected_.has_value(); })) {
        SB_LOG(ERROR) << "Firebolt client connection timed out.";
        connected_ = false;
      }
      break;
    case Firebolt::Error::AlreadyConnected:
      connected_ = true;
      break;
    default:
      connected_ = false;
      SB_LOG(ERROR) << "Firebolt client connection failed, error = " << rc;
      break;
  }

  if (connected_.value_or(false)) {
    SB_LOG(INFO) << "Firebolt client connected.";
    const auto connected_tp = std::chrono::steady_clock::now();
    device_.init();
    text_to_speech_.init();
    #if defined(FIREBOLT_LEGACY_RPC_V1) && FIREBOLT_LEGACY_RPC_V1
    if (cfg.legacyRPCv1) {
      // Let gateway know we're ready to receive notifications
      auto& gateway = Firebolt::Transport::GetGatewayInstance();
      auto result = gateway.request("lifecycle.ready", {}).get();
      if (!result) {
        SB_LOG(ERROR) << "lifecycle.ready() failed, error code = " << result.error();
      }
    }
    #endif
    const auto init_completed_tp = std::chrono::steady_clock::now();
    SB_LOG(INFO) << "Firebolt init completed."
                 << " Connect took: " << std::chrono::duration_cast<std::chrono::milliseconds>(connected_tp - start_tp).count() << " ms,"
                 << " init took: " << std::chrono::duration_cast<std::chrono::milliseconds>(init_completed_tp - connected_tp).count() << " ms,"
                 << " total: " << std::chrono::duration_cast<std::chrono::milliseconds>(init_completed_tp - start_tp).count() << " ms.";
  }
}

IDevice& FireboltInterface::device() {
  lazy_init();
  return device_;
}

ITextToSpeech& FireboltInterface::text_to_speech() {
  lazy_init();
  return text_to_speech_;
}

IAccessibility& FireboltInterface::accessibility() {
  lazy_init();
  return accessibility_;
}

IAdvertising& FireboltInterface::advertising() {
  lazy_init();
  return advertising_;
}

void FireboltInterface::initialize() {
  lazy_init();

#if defined(ENABLE_FIREBOLT_LIFECYCLE) && ENABLE_FIREBOLT_LIFECYCLE
  SB_CHECK(connected_.value_or(false));
  SB_LOG(INFO) << "Initializing Firebolt Lifecycle";
  const auto start_tp = std::chrono::steady_clock::now();
  lifecycle_ = std::make_unique<FireboltLifecycle>();
  lifecycle_->initialize();
  const auto end_tp = std::chrono::steady_clock::now();
  SB_LOG(INFO) << "Firebolt Lifecycle initialization took:"
               << std::chrono::duration_cast<std::chrono::milliseconds>(end_tp - start_tp).count() << " ms.";
#endif
}

void FireboltInterface::teardown() {
#if defined(ENABLE_FIREBOLT_LIFECYCLE) && ENABLE_FIREBOLT_LIFECYCLE
  if (lifecycle_) {
    lifecycle_->teardown();
    lifecycle_.reset();
  }
#endif
  Firebolt::IFireboltAccessor::Instance().Disconnect();
}

void FireboltInterface::suspend() {
  std::unique_lock<std::mutex> lock { mutex_ };
  if (connected_.value_or(false)) {
    accessibility_.unsubscribe();
    text_to_speech_.unsubscribe();
    device_.unsubscribe();
    localization_.unsubscribe();
  }
}

void FireboltInterface::resume() {
  std::unique_lock<std::mutex> lock { mutex_ };
  if (connected_.value_or(false)) {
    // Release the lock: resubscribe() issues Firebolt calls.
    lock.unlock();
    device_.resubscribe();
  }
}

ILocalization& FireboltInterface::localization() {
  lazy_init();
  return localization_;
}

}  // namespace platform
}  // namespace shared
}  // namespace rdk
}  // namespace starboard
}  // namespace third_party
