/*
 * If not stated otherwise in this file or this component's LICENSE file the
 * following copyright and licenses apply:
 *
 * Copyright 2026 RDK Management
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * NOTE: DO NOT USE IN PRODUCTION
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 */
#include "starboard/shared/starboard/microphone/microphone_internal.h"

#include "starboard/common/log.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <netdb.h>
#include <netinet/tcp.h>
#include <random>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

const SbMicrophoneId kMicrophoneId = reinterpret_cast<SbMicrophoneId>(1);
const int kSampleRateInHz = 16000;
const int kMinReadSizeBytes = 320;
const char kMicrophoneLabel[] = "RDK Microphone";
const size_t kMaxBufferedAudioBytes = 512 * 1024;
const size_t kMaxWebSocketPayloadBytes = 1024 * 1024;
const char kDefaultWebSocketUrl[] = "ws://127.0.0.1:9881/mic";
const char kWebSocketGuid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

enum SoftMicLogLevel {
  kSoftMicLogDebug,
  kSoftMicLogInfo,
  kSoftMicLogWarning,
  kSoftMicLogError,
};

int SoftMicLogThreshold() {
  static const int threshold = []() {
    const char* configured_level = std::getenv("SB_SOFTMIC_LOG_LEVEL");
    if (configured_level == nullptr || configured_level[0] == '\0') {
      return kSoftMicLogWarning;
    }

    std::string level(configured_level);
    std::transform(level.begin(), level.end(), level.begin(), [](unsigned char character) {
      return static_cast<char>(std::toupper(character));
    });
    if (level == "DEBUG") {
      return kSoftMicLogDebug;
    }
    if (level == "INFO") {
      return kSoftMicLogInfo;
    }
    if (level == "WARNING" || level == "WARN") {
      return kSoftMicLogWarning;
    }
    if (level == "ERROR") {
      return kSoftMicLogError;
    }

    SB_LOG(WARNING) << "Invalid SB_SOFTMIC_LOG_LEVEL='" << configured_level
                    << "'; using WARNING";
    return kSoftMicLogWarning;
  }();
  return threshold;
}

bool SoftMicLogEnabled(SoftMicLogLevel level) {
  return static_cast<int>(level) >= SoftMicLogThreshold();
}

struct ParsedUrl {
  std::string host;
  std::string port;
  std::string path;
};

uint32_t RotateLeft(uint32_t value, uint32_t amount) {
  return (value << amount) | (value >> (32 - amount));
}

std::array<uint8_t, 20> Sha1(const std::string& value) {
  std::vector<uint8_t> message(value.begin(), value.end());
  const uint64_t bit_length = static_cast<uint64_t>(message.size()) * 8;
  message.push_back(0x80);
  while (message.size() % 64 != 56) {
    message.push_back(0);
  }
  for (int shift = 56; shift >= 0; shift -= 8) {
    message.push_back(static_cast<uint8_t>(bit_length >> shift));
  }

  uint32_t h0 = 0x67452301;
  uint32_t h1 = 0xEFCDAB89;
  uint32_t h2 = 0x98BADCFE;
  uint32_t h3 = 0x10325476;
  uint32_t h4 = 0xC3D2E1F0;
  for (size_t block = 0; block < message.size(); block += 64) {
    uint32_t words[80] = {};
    for (size_t index = 0; index < 16; ++index) {
      const size_t offset = block + index * 4;
      words[index] = (static_cast<uint32_t>(message[offset]) << 24) |
                     (static_cast<uint32_t>(message[offset + 1]) << 16) |
                     (static_cast<uint32_t>(message[offset + 2]) << 8) |
                     static_cast<uint32_t>(message[offset + 3]);
    }
    for (size_t index = 16; index < 80; ++index) {
      words[index] = RotateLeft(words[index - 3] ^ words[index - 8] ^
                                    words[index - 14] ^ words[index - 16],
                                1);
    }

    uint32_t a = h0;
    uint32_t b = h1;
    uint32_t c = h2;
    uint32_t d = h3;
    uint32_t e = h4;
    for (size_t index = 0; index < 80; ++index) {
      uint32_t function = 0;
      uint32_t constant = 0;
      if (index < 20) {
        function = (b & c) | ((~b) & d);
        constant = 0x5A827999;
      } else if (index < 40) {
        function = b ^ c ^ d;
        constant = 0x6ED9EBA1;
      } else if (index < 60) {
        function = (b & c) | (b & d) | (c & d);
        constant = 0x8F1BBCDC;
      } else {
        function = b ^ c ^ d;
        constant = 0xCA62C1D6;
      }
      const uint32_t next = RotateLeft(a, 5) + function + e + constant + words[index];
      e = d;
      d = c;
      c = RotateLeft(b, 30);
      b = a;
      a = next;
    }
    h0 += a;
    h1 += b;
    h2 += c;
    h3 += d;
    h4 += e;
  }

  std::array<uint8_t, 20> digest{};
  const uint32_t words[] = {h0, h1, h2, h3, h4};
  for (size_t index = 0; index < 5; ++index) {
    for (size_t byte = 0; byte < 4; ++byte) {
      digest[index * 4 + byte] = static_cast<uint8_t>(words[index] >> (24 - byte * 8));
    }
  }
  return digest;
}

std::string Base64(const uint8_t* bytes, size_t size) {
  static const char alphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string result;
  result.reserve(((size + 2) / 3) * 4);
  for (size_t offset = 0; offset < size; offset += 3) {
    const uint32_t first = bytes[offset];
    const uint32_t second = offset + 1 < size ? bytes[offset + 1] : 0;
    const uint32_t third = offset + 2 < size ? bytes[offset + 2] : 0;
    const uint32_t value = (first << 16) | (second << 8) | third;
    result.push_back(alphabet[(value >> 18) & 0x3F]);
    result.push_back(alphabet[(value >> 12) & 0x3F]);
    result.push_back(offset + 1 < size ? alphabet[(value >> 6) & 0x3F] : '=');
    result.push_back(offset + 2 < size ? alphabet[value & 0x3F] : '=');
  }
  return result;
}

bool ParseUrl(const std::string& url, ParsedUrl* parsed) {
  const std::string scheme = "ws://";
  if (url.compare(0, scheme.size(), scheme) != 0) {
    return false;
  }
  const size_t authority_start = scheme.size();
  const size_t path_start = url.find('/', authority_start);
  const std::string authority = url.substr(
      authority_start, path_start == std::string::npos ? std::string::npos
                                                       : path_start - authority_start);
  size_t port_separator = std::string::npos;
  if (!authority.empty() && authority[0] == '[') {
    const size_t closing_bracket = authority.find(']');
    if (closing_bracket == std::string::npos || closing_bracket + 1 >= authority.size() ||
        authority[closing_bracket + 1] != ':') {
      return false;
    }
    parsed->host = authority.substr(1, closing_bracket - 1);
    port_separator = closing_bracket + 1;
  } else {
    port_separator = authority.rfind(':');
    if (port_separator == std::string::npos || port_separator == 0) {
      return false;
    }
    parsed->host = authority.substr(0, port_separator);
  }
  if (port_separator + 1 >= authority.size()) {
    return false;
  }
  parsed->port = authority.substr(port_separator + 1);
  parsed->path = path_start == std::string::npos ? "/" : url.substr(path_start);
  return true;
}

bool SendAll(int socket_fd, const uint8_t* bytes, size_t size) {
  size_t offset = 0;
  while (offset < size) {
    const ssize_t sent = send(socket_fd, bytes + offset, size - offset, MSG_NOSIGNAL);
    if (sent < 0 && errno == EINTR) {
      continue;
    }
    if (sent <= 0) {
      return false;
    }
    offset += static_cast<size_t>(sent);
  }
  return true;
}

bool ReadExact(int socket_fd, uint8_t* bytes, size_t size) {
  size_t offset = 0;
  while (offset < size) {
    const ssize_t received = recv(socket_fd, bytes + offset, size - offset, 0);
    if (received < 0 && errno == EINTR) {
      continue;
    }
    if (received <= 0) {
      return false;
    }
    offset += static_cast<size_t>(received);
  }
  return true;
}

bool ReadHttpHeader(int socket_fd, std::string* response) {
  response->clear();
  char byte = 0;
  while (response->size() < 8192) {
    if (recv(socket_fd, &byte, 1, 0) != 1) {
      return false;
    }
    response->push_back(byte);
    if (response->size() >= 4 && response->compare(response->size() - 4, 4, "\r\n\r\n") == 0) {
      return true;
    }
  }
  return false;
}

std::string HeaderValue(const std::string& response, const std::string& name) {
  std::string lower_name = name;
  std::transform(lower_name.begin(), lower_name.end(), lower_name.begin(), ::tolower);
  size_t line_start = response.find("\r\n");
  while (line_start != std::string::npos && line_start + 2 < response.size()) {
    line_start += 2;
    const size_t line_end = response.find("\r\n", line_start);
    if (line_end == std::string::npos || line_end == line_start) {
      break;
    }
    const size_t separator = response.find(':', line_start);
    if (separator != std::string::npos && separator < line_end) {
      std::string key = response.substr(line_start, separator - line_start);
      std::transform(key.begin(), key.end(), key.begin(), ::tolower);
      if (key == lower_name) {
        size_t value_start = separator + 1;
        while (value_start < line_end && (response[value_start] == ' ' || response[value_start] == '\t')) {
          ++value_start;
        }
        return response.substr(value_start, line_end - value_start);
      }
    }
    line_start = line_end;
  }
  return std::string();
}

bool IsSyncMessage(const std::vector<uint8_t>& payload) {
  const std::string text(payload.begin(), payload.end());
  const size_t type_position = text.find("\"type\"");
  if (type_position == std::string::npos) {
    return false;
  }

  size_t position = type_position + 6;
  while (position < text.size() &&
         (text[position] == ' ' || text[position] == '\t' ||
          text[position] == '\r' || text[position] == '\n')) {
    ++position;
  }
  if (position >= text.size() || text[position++] != ':') {
    return false;
  }
  while (position < text.size() &&
         (text[position] == ' ' || text[position] == '\t' ||
          text[position] == '\r' || text[position] == '\n')) {
    ++position;
  }
  return text.compare(position, 6, "\"SYNC\"") == 0;
}

std::string MakeWebSocketKey() {
  std::array<uint8_t, 16> nonce{};
  std::random_device random;
  for (uint8_t& byte : nonce) {
    byte = static_cast<uint8_t>(random());
  }
  return Base64(nonce.data(), nonce.size());
}

bool Handshake(int socket_fd, const ParsedUrl& url) {
  const std::string key = MakeWebSocketKey();
  const std::string host_header = url.host.find(':') == std::string::npos
                                      ? url.host
                                      : "[" + url.host + "]";
  const std::string request =
      "GET " + url.path + " HTTP/1.1\r\nHost: " + host_header + ":" + url.port +
      "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " +
      key + "\r\nSec-WebSocket-Version: 13\r\n\r\n";
  if (!SendAll(socket_fd, reinterpret_cast<const uint8_t*>(request.data()), request.size())) {
    return false;
  }
  std::string response;
  if (!ReadHttpHeader(socket_fd, &response) || response.find(" 101 ") == std::string::npos) {
    return false;
  }
  const auto digest = Sha1(key + kWebSocketGuid);
  return HeaderValue(response, "sec-websocket-accept") == Base64(digest.data(), digest.size());
}

bool SendClientFrame(int socket_fd, uint8_t opcode, const uint8_t* payload, size_t size) {
  if (size > kMaxWebSocketPayloadBytes) {
    return false;
  }
  std::array<uint8_t, 4> mask{};
  std::random_device random;
  for (uint8_t& byte : mask) {
    byte = static_cast<uint8_t>(random());
  }

  std::vector<uint8_t> frame;
  frame.reserve(size + 14);
  frame.push_back(static_cast<uint8_t>(0x80 | opcode));
  if (size < 126) {
    frame.push_back(static_cast<uint8_t>(0x80 | size));
  } else if (size <= 0xFFFF) {
    frame.push_back(0xFE);
    frame.push_back(static_cast<uint8_t>(size >> 8));
    frame.push_back(static_cast<uint8_t>(size));
  } else {
    frame.push_back(0xFF);
    const uint64_t length = size;
    for (int shift = 56; shift >= 0; shift -= 8) {
      frame.push_back(static_cast<uint8_t>(length >> shift));
    }
  }
  frame.insert(frame.end(), mask.begin(), mask.end());
  for (size_t index = 0; index < size; ++index) {
    frame.push_back(payload[index] ^ mask[index % mask.size()]);
  }
  return SendAll(socket_fd, frame.data(), frame.size());
}

class SoftMicClient {
 public:
  SoftMicClient()
      : socket_fd_(-1), running_(true), opened_(false) {
    const char* configured_url = std::getenv("SB_SOFTMIC_URL");
    url_ = configured_url == nullptr ? kDefaultWebSocketUrl : configured_url;
    worker_ = std::thread(&SoftMicClient::Run, this);
  }

  ~SoftMicClient() {
    running_.store(false);
    {
      std::lock_guard<std::mutex> lock(socket_mutex_);
      if (socket_fd_ >= 0) {
        shutdown(socket_fd_, SHUT_RDWR);
        close(socket_fd_);
        socket_fd_ = -1;
      }
    }
    if (worker_.joinable()) {
      worker_.join();
    }
  }

  void Open() {
    std::lock_guard<std::mutex> lock(mutex_);
    audio_.clear();
    opened_ = true;
  }

  void Close() {
    std::lock_guard<std::mutex> lock(mutex_);
    opened_ = false;
    audio_.clear();
  }

  int Read(void* output, int capacity) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!opened_ || output == nullptr || capacity <= 0) {
      return 0;
    }
    const int count = std::min(capacity, static_cast<int>(audio_.size()));
    auto* destination = static_cast<uint8_t*>(output);
    for (int index = 0; index < count; ++index) {
      destination[index] = audio_.front();
      audio_.pop_front();
    }
    return count;
  }

 private:
  int Connect(const ParsedUrl& url) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* addresses = nullptr;
    if (getaddrinfo(url.host.c_str(), url.port.c_str(), &hints, &addresses) != 0) {
      return -1;
    }
    int connected_fd = -1;
    for (addrinfo* address = addresses; address != nullptr; address = address->ai_next) {
      const int fd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
      if (fd < 0) {
        continue;
      }
      if (connect(fd, address->ai_addr, address->ai_addrlen) == 0) {
        const int no_delay = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &no_delay, sizeof(no_delay));
        connected_fd = fd;
        break;
      }
      close(fd);
    }
    freeaddrinfo(addresses);
    return connected_fd;
  }

  bool ReceiveFrame(int fd) {
    uint8_t header[2];
    if (!ReadExact(fd, header, sizeof(header))) {
      return false;
    }
    const bool final = (header[0] & 0x80) != 0;
    const uint8_t opcode = header[0] & 0x0F;
    const bool masked = (header[1] & 0x80) != 0;
    uint64_t size = header[1] & 0x7F;
    if (!final || (header[0] & 0x70) != 0) {
      return false;
    }
    if (size == 126) {
      uint8_t extended[2];
      if (!ReadExact(fd, extended, sizeof(extended))) {
        return false;
      }
      size = (static_cast<uint64_t>(extended[0]) << 8) | extended[1];
    } else if (size == 127) {
      uint8_t extended[8];
      if (!ReadExact(fd, extended, sizeof(extended))) {
        return false;
      }
      size = 0;
      for (uint8_t byte : extended) {
        size = (size << 8) | byte;
      }
    }
    if (size > kMaxWebSocketPayloadBytes || (opcode >= 0x8 && size > 125)) {
      return false;
    }
    std::array<uint8_t, 4> mask{};
    if (masked && !ReadExact(fd, mask.data(), mask.size())) {
      return false;
    }
    std::vector<uint8_t> payload(static_cast<size_t>(size));
    if (size > 0 && !ReadExact(fd, payload.data(), payload.size())) {
      return false;
    }
    if (masked) {
      for (size_t index = 0; index < payload.size(); ++index) {
        payload[index] ^= mask[index % mask.size()];
      }
    }

    if (opcode == 0x2) {
      std::lock_guard<std::mutex> lock(mutex_);
      if (opened_) {
        if (payload.size() >= kMaxBufferedAudioBytes) {
          audio_.clear();
          audio_.insert(audio_.end(), payload.end() - kMaxBufferedAudioBytes,
                        payload.end());
          return true;
        }
        const size_t overflow = audio_.size() + payload.size() > kMaxBufferedAudioBytes
                                   ? audio_.size() + payload.size() - kMaxBufferedAudioBytes
                                   : 0;
        for (size_t index = 0; index < overflow; ++index) {
          audio_.pop_front();
        }
        audio_.insert(audio_.end(), payload.begin(), payload.end());
      }
    } else if (opcode == 0x8) {
      SendClientFrame(fd, 0x8, payload.data(), payload.size());
      return false;
    } else if (opcode == 0x9) {
      return SendClientFrame(fd, 0xA, payload.data(), payload.size());
    } else if (opcode == 0x1) {
      if (IsSyncMessage(payload)) {
        std::lock_guard<std::mutex> lock(mutex_);
        audio_.clear();
        if (SoftMicLogEnabled(kSoftMicLogDebug)) {
          SB_LOG(INFO) << "Received SoftMic SYNC; cleared buffered audio";
        }
      } else if (SoftMicLogEnabled(kSoftMicLogDebug)) {
        SB_LOG(INFO) << "Ignoring unrecognized SoftMic text frame";
      }
    } else if (opcode != 0xA) {
      return false;
    }
    return true;
  }

  void Run() {
    ParsedUrl parsed;
    if (!ParseUrl(url_, &parsed)) {
      if (SoftMicLogEnabled(kSoftMicLogError)) {
        SB_LOG(ERROR) << "Invalid SB_SOFTMIC_URL; expected ws://host:port/path";
      }
      return;
    }
    uint32_t retry_ms = 100;
    while (running_.load()) {
      int fd = Connect(parsed);
      if (fd >= 0) {
        {
          std::lock_guard<std::mutex> lock(socket_mutex_);
          if (!running_.load()) {
            close(fd);
            break;
          }
          socket_fd_ = fd;
        }
        if (Handshake(fd, parsed)) {
          if (SoftMicLogEnabled(kSoftMicLogInfo)) {
            SB_LOG(INFO) << "Connected to softmic-daemon at " << url_;
          }
          static const uint8_t sync_request[] = "{\"type\":\"SYNC_REQ\",\"version\":1}";
          if (!SendClientFrame(fd, 0x1, sync_request, sizeof(sync_request) - 1) &&
              SoftMicLogEnabled(kSoftMicLogWarning)) {
            SB_LOG(WARNING) << "Failed to send SoftMic SYNC_REQ";
          }
          retry_ms = 100;
          while (running_.load() && ReceiveFrame(fd)) {
          }
          if (running_.load() && SoftMicLogEnabled(kSoftMicLogInfo)) {
            SB_LOG(INFO) << "Disconnected from softmic-daemon";
          }
        } else if (SoftMicLogEnabled(kSoftMicLogWarning)) {
          SB_LOG(WARNING) << "SoftMic WebSocket handshake failed at " << url_;
        }
        {
          std::lock_guard<std::mutex> lock(socket_mutex_);
          if (socket_fd_ == fd) {
            socket_fd_ = -1;
            shutdown(fd, SHUT_RDWR);
            close(fd);
          }
        }
      } else if (SoftMicLogEnabled(kSoftMicLogDebug)) {
        SB_LOG(INFO) << "SoftMic connect failed; retrying in " << retry_ms << " ms";
      }
      for (uint32_t elapsed = 0; running_.load() && elapsed < retry_ms; elapsed += 20) {
        usleep(20000);
      }
      retry_ms = std::min(retry_ms * 2, 2000U);
    }
  }

  std::string url_;
  int socket_fd_;
  std::atomic<bool> running_;
  std::mutex socket_mutex_;
  std::mutex mutex_;
  std::deque<uint8_t> audio_;
  bool opened_;
  std::thread worker_;
};

class SbMicrophoneImpl : public SbMicrophonePrivate {
 public:
  explicit SbMicrophoneImpl(int buffer_size_bytes)
  : buffer_size_bytes_(buffer_size_bytes), client_() {}

  bool Open() override {
    client_.Open();
    return true;
  }

  bool Close() override {
    client_.Close();
    return true;
  }

  int Read(void* out_audio_data, int audio_data_size) override {
    if (audio_data_size < kMinReadSizeBytes) {
      if (SoftMicLogEnabled(kSoftMicLogWarning)) {
        SB_LOG(WARNING) << "SoftMic read size below minimum: " << audio_data_size;
      }
      return 0;
    }
    return client_.Read(out_audio_data, std::min(audio_data_size, buffer_size_bytes_));
  }

 private:
  const int buffer_size_bytes_;
  SoftMicClient client_;
};

SbMicrophone s_microphone = kSbMicrophoneInvalid;

}  // namespace

int SbMicrophonePrivate::GetAvailableMicrophones(SbMicrophoneInfo* out_info_array,
                                                 int info_array_size) {
  if (out_info_array && info_array_size > 0) {
    out_info_array[0].id = kMicrophoneId;
    out_info_array[0].type = kSbMicrophoneUnknown;
    out_info_array[0].max_sample_rate_hz = kSampleRateInHz;
    out_info_array[0].min_read_size = kMinReadSizeBytes;
    std::strncpy(out_info_array[0].label, kMicrophoneLabel,
                 sizeof(out_info_array[0].label) - 1);
    out_info_array[0].label[sizeof(out_info_array[0].label) - 1] = '\0';
  }
  return 1;
}

bool SbMicrophonePrivate::IsMicrophoneSampleRateSupported(SbMicrophoneId id,
                                                          int sample_rate_in_hz) {
  return SbMicrophoneIdIsValid(id) && id == kMicrophoneId &&
         sample_rate_in_hz == kSampleRateInHz;
}

SbMicrophone SbMicrophonePrivate::CreateMicrophone(SbMicrophoneId id,
                                                   int sample_rate_in_hz,
                                                   int buffer_size_bytes) {
  if (!SbMicrophoneIdIsValid(id) || id != kMicrophoneId ||
      !IsMicrophoneSampleRateSupported(id, sample_rate_in_hz) ||
      buffer_size_bytes <= 0 || s_microphone != kSbMicrophoneInvalid) {
    return kSbMicrophoneInvalid;
  }
  s_microphone = new SbMicrophoneImpl(buffer_size_bytes);
  return s_microphone;
}

void SbMicrophonePrivate::DestroyMicrophone(SbMicrophone microphone) {
  if (!SbMicrophoneIsValid(microphone)) {
    return;
  }
  if (s_microphone == microphone) {
    s_microphone->Close();
    delete s_microphone;
    s_microphone = kSbMicrophoneInvalid;
  }
}
