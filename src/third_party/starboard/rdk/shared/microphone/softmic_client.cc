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
 * WARNING: DO NOT USE IN PRODUCTION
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
#include <limits>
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

constexpr uintptr_t kMicrophoneIdValue = 1;
const SbMicrophoneId kMicrophoneId = reinterpret_cast<SbMicrophoneId>(kMicrophoneIdValue);
const int kSampleRateInHz = 16000;
const int kMinReadSizeBytes = sizeof(int16_t);
const char kMicrophoneLabel[] = "RDK Microphone";
const size_t kMaxBufferedAudioBytes = 512 * 1024;
const size_t kMaxWebSocketPayloadBytes = 1024 * 1024;
const size_t kHttpHeaderMaxBytes = 8192;
const uint32_t kRetryInitialMs = 100;
const uint32_t kRetryMaximumMs = 2000;
const uint32_t kRetryStepMs = 20;
const uint32_t kRetrySleepUs = 20000;
const char kDefaultWebSocketUrl[] = "ws://127.0.0.1:9881/mic";
const char kWebSocketGuid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
const char kHttpSwitchingProtocols[] = " 101 ";
const char kLogTag[] = "SoftMic: ";

constexpr uint8_t kWebSocketFinalFrameFlag = 0x80;
constexpr uint8_t kWebSocketReservedFlagsMask = 0x70;
constexpr uint8_t kWebSocketOpcodeMask = 0x0F;
constexpr uint8_t kWebSocketMaskedFlag = 0x80;
constexpr uint8_t kWebSocketPayloadLengthMask = 0x7F;
constexpr uint8_t kWebSocketPayloadLength16Bit = 126;
constexpr uint8_t kWebSocketPayloadLength64Bit = 127;
constexpr uint8_t kWebSocketControlPayloadMax = 125;
constexpr uint64_t kWebSocketMax16BitPayload = 0xFFFF;
constexpr uint64_t kWebSocketMin64BitPayload = 65536;
constexpr size_t kWebSocket16BitLengthSize = 2;
constexpr size_t kWebSocket64BitLengthSize = 8;
constexpr uint8_t kWebSocket64BitLengthMSBMask = 0x80;
constexpr size_t kWebSocketMaskSize = 4;
constexpr size_t kWebSocketNonceSize = 16;
constexpr size_t kWebSocketFrameHeaderReserve = 14;
constexpr size_t kHttpHeaderEndSize = 4;

constexpr uint8_t kWebSocketOpcodeContinuation = 0x0;
constexpr uint8_t kWebSocketOpcodeText = 0x1;
constexpr uint8_t kWebSocketOpcodeBinary = 0x2;
constexpr uint8_t kWebSocketOpcodeClose = 0x8;
constexpr uint8_t kWebSocketOpcodePing = 0x9;
constexpr uint8_t kWebSocketOpcodePong = 0xA;

constexpr size_t kSha1DigestSize = 20;
constexpr size_t kSha1BlockSize = 64;
constexpr size_t kSha1WordCount = 80;
constexpr size_t kSha1InitialWords = 16;
constexpr size_t kSha1DigestWordCount = 5;
constexpr size_t kSha1BytesPerWord = 4;
constexpr size_t kSha1PaddingLengthBoundary = 56;
constexpr uint32_t kSha1Constant1 = 0x5A827999;
constexpr uint32_t kSha1Constant2 = 0x6ED9EBA1;
constexpr uint32_t kSha1Constant3 = 0x8F1BBCDC;
constexpr uint32_t kSha1Constant4 = 0xCA62C1D6;

constexpr size_t kBase64InputBlockSize = 3;
constexpr size_t kBase64OutputBlockSize = 4;
constexpr size_t kBitsPerByte = 8;
constexpr uint8_t kSha1PaddingMarker = 0x80;
constexpr uint32_t kSha1InitialH0 = 0x67452301;
constexpr uint32_t kSha1InitialH1 = 0xEFCDAB89;
constexpr uint32_t kSha1InitialH2 = 0x98BADCFE;
constexpr uint32_t kSha1InitialH3 = 0x10325476;
constexpr uint32_t kSha1InitialH4 = 0xC3D2E1F0;
constexpr size_t kSha1RoundBoundary1 = 20;
constexpr size_t kSha1RoundBoundary2 = 40;
constexpr size_t kSha1RoundBoundary3 = 60;
constexpr uint32_t kSha1RotateLeft5 = 5;
constexpr uint32_t kSha1RotateLeft30 = 30;
constexpr size_t kUint32BitCount = 32;
constexpr uint32_t kSha1ScheduleRotateLeft = 1;
constexpr size_t kSha1WordShift24 = 24;
constexpr size_t kSha1WordShift16 = 16;
constexpr size_t kSha1WordShift8 = 8;
constexpr size_t kSha1BytesPerInitialWordShift = 24;
constexpr size_t kSha1ByteShiftStep = 8;
constexpr uint8_t kBase64Mask = 0x3F;
constexpr uint32_t kBase64Shift18 = 18;
constexpr uint32_t kBase64Shift12 = 12;
constexpr uint32_t kBase64Shift6 = 6;
constexpr uint32_t kBase64Shift16 = 16;
constexpr uint8_t kJsonColon = ':';
constexpr uint8_t kJsonObjectOpen = '{';
constexpr uint8_t kJsonObjectClose = '}';
constexpr uint8_t kJsonStringQuote = '"';
constexpr uint8_t kJsonEscape = '\\';

enum SoftMicLogLevel {
  kSoftMicLogDebug,
  kSoftMicLogInfo,
  kSoftMicLogWarning,
  kSoftMicLogError,
};

/**
 * Returns the current soft microphone log threshold.
 * The threshold is determined by the SB_SOFTMIC_LOG_LEVEL environment variable.
 * If the variable is not set or contains an invalid value, the default threshold is WARNING.
 * @return The current soft microphone log threshold as an integer.
 */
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

    SB_LOG(WARNING) << kLogTag << "Invalid SB_SOFTMIC_LOG_LEVEL='" << configured_level << "'; using WARNING";
    return kSoftMicLogWarning;
  }();
  return threshold;
}

/**
 * Checks if the specified soft microphone log level is enabled.
 * @param level The log level to check.
 * @return True if the log level is enabled, false otherwise.
 */
bool SoftMicLogEnabled(SoftMicLogLevel level) {
  return static_cast<int>(level) >= SoftMicLogThreshold();
}

struct ParsedUrl {
  std::string host;
  std::string port;
  std::string path;
};

uint32_t RotateLeft(uint32_t value, uint32_t amount) {
  return (value << amount) | (value >> (kUint32BitCount - amount));
}

/**
 * Computes the SHA-1 digest of the given string.
 * SHA-1 is used only for the RFC 6455 WebSocket handshake Sec-WebSocket-Accept value.
 * @param value The input string to hash.
 * @return A 20-byte array containing the SHA-1 digest.
 */
std::array<uint8_t, kSha1DigestSize> Sha1(const std::string& value) {
  std::vector<uint8_t> message(value.begin(), value.end());
  const uint64_t bit_length = static_cast<uint64_t>(message.size()) * kBitsPerByte;
  message.push_back(kSha1PaddingMarker);
  while (message.size() % kSha1BlockSize != kSha1PaddingLengthBoundary) {
    message.push_back(0);
  }
  for (int shift = 56; shift >= 0; shift -= kBitsPerByte) {
    message.push_back(static_cast<uint8_t>(bit_length >> shift));
  }

  uint32_t h0 = kSha1InitialH0;
  uint32_t h1 = kSha1InitialH1;
  uint32_t h2 = kSha1InitialH2;
  uint32_t h3 = kSha1InitialH3;
  uint32_t h4 = kSha1InitialH4;
  for (size_t block = 0; block < message.size(); block += kSha1BlockSize) {
    uint32_t words[kSha1WordCount] = {};
    for (size_t index = 0; index < kSha1InitialWords; ++index) {
      const size_t offset = block + index * kSha1BytesPerWord;
      words[index] = (static_cast<uint32_t>(message[offset]) << kSha1WordShift24) |
                     (static_cast<uint32_t>(message[offset + 1]) << kSha1WordShift16) |
                     (static_cast<uint32_t>(message[offset + 2]) << kSha1WordShift8) |
                     static_cast<uint32_t>(message[offset + 3]);
    }
    for (size_t index = kSha1InitialWords; index < kSha1WordCount; ++index) {
      words[index] = RotateLeft(words[index - 3] ^ words[index - 8] ^
                                    words[index - 14] ^ words[index - 16],
                                kSha1ScheduleRotateLeft);
    }

    uint32_t a = h0;
    uint32_t b = h1;
    uint32_t c = h2;
    uint32_t d = h3;
    uint32_t e = h4;
    for (size_t index = 0; index < kSha1WordCount; ++index) {
      uint32_t function = 0;
      uint32_t constant = 0;
      if (index < kSha1RoundBoundary1) {
        function = (b & c) | ((~b) & d);
        constant = kSha1Constant1;
      } else if (index < kSha1RoundBoundary2) {
        function = b ^ c ^ d;
        constant = kSha1Constant2;
      } else if (index < kSha1RoundBoundary3) {
        function = (b & c) | (b & d) | (c & d);
        constant = kSha1Constant3;
      } else {
        function = b ^ c ^ d;
        constant = kSha1Constant4;
      }
      const uint32_t next = RotateLeft(a, kSha1RotateLeft5) + function + e + constant + words[index];
      e = d;
      d = c;
      c = RotateLeft(b, kSha1RotateLeft30);
      b = a;
      a = next;
    }
    h0 += a;
    h1 += b;
    h2 += c;
    h3 += d;
    h4 += e;
  }

  std::array<uint8_t, kSha1DigestSize> digest{};
  const uint32_t words[] = {h0, h1, h2, h3, h4};
  for (size_t index = 0; index < kSha1DigestWordCount; ++index) {
    for (size_t byte = 0; byte < kSha1BytesPerWord; ++byte) {
      digest[index * kSha1BytesPerWord + byte] =
          static_cast<uint8_t>(
              words[index] >>
              (kSha1BytesPerInitialWordShift - byte * kSha1ByteShiftStep));
    }
  }
  return digest;
}

/**
 * Encodes the given byte array into a Base64 string.
 * @param bytes The input byte array.
 * @param size The size of the input byte array.
 * @return The Base64-encoded string.
 */
std::string Base64(const uint8_t* bytes, size_t size) {
  static const char alphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string result;
  result.reserve(((size + kBase64InputBlockSize - 1) / kBase64InputBlockSize) *
                 kBase64OutputBlockSize);
  for (size_t offset = 0; offset < size; offset += kBase64InputBlockSize) {
    const uint32_t first = bytes[offset];
    const uint32_t second = offset + 1 < size ? bytes[offset + 1] : 0;
    const uint32_t third = offset + 2 < size ? bytes[offset + 2] : 0;
    const uint32_t value = (first << kBase64Shift16) |
                           (second << kBitsPerByte) | third;
    result.push_back(alphabet[(value >> kBase64Shift18) & kBase64Mask]);
    result.push_back(alphabet[(value >> kBase64Shift12) & kBase64Mask]);
    result.push_back(offset + 1 < size ? alphabet[(value >> kBase64Shift6) & kBase64Mask] : '=');
    result.push_back(offset + 2 < size ? alphabet[value & kBase64Mask] : '=');
  }
  return result;
}

/**
 * Parses the given WebSocket URL into its components.
 * @param url The WebSocket URL to parse.
 * @param parsed The structure to store the parsed URL components.
 * @return True if the URL was successfully parsed, false otherwise.
 */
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

/**
 * Sends all bytes over the specified socket.
 * @param socket_fd The socket file descriptor.
 * @param bytes The byte array to send.
 * @param size The size of the byte array.
 * @return True if all bytes were successfully sent, false otherwise.
 */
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

/**
 * Reads the exact number of bytes from the specified socket.
 * @param socket_fd The socket file descriptor.
 * @param bytes The buffer to store the received bytes.
 * @param size The number of bytes to read.
 * @return True if the exact number of bytes were successfully read, false otherwise.
 */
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

// Receive and validate only the HTTP upgrade response header before switching protocols.
/**
 * Reads the HTTP header from the specified socket.
 * @param socket_fd The socket file descriptor.
 * @param response The string to store the received HTTP header.
 * @return True if the HTTP header was successfully read, false otherwise.
 */
bool ReadHttpHeader(int socket_fd, std::string* response) {
  response->clear();
  char byte = 0;
  while (response->size() < kHttpHeaderMaxBytes) {
    if (recv(socket_fd, &byte, 1, 0) != 1) {
      return false;
    }
    response->push_back(byte);
    if (response->size() >= kHttpHeaderEndSize &&
        response->compare(response->size() - kHttpHeaderEndSize,
                          kHttpHeaderEndSize, "\r\n\r\n") == 0) {
      return true;
    }
  }
  return false;
}

/**
 * Retrieves the value of the specified HTTP header from the response.
 * @param response The HTTP response string.
 * @param name The name of the header to retrieve.
 * @return The value of the specified header, or an empty string if not found.
 */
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

// Validate only the daemon control contract needed by Larboard; unknown text frames are ignored.
/**
 * Checks if the given WebSocket payload is a synchronization message.
 * @param payload The WebSocket payload as a vector of bytes.
 * @return True if the payload is a synchronization message, false otherwise.
 */
bool IsSyncMessage(const std::vector<uint8_t>& payload) {
  const std::string text(payload.begin(), payload.end());
  if (text.size() < 2 ||
      text.front() != kJsonObjectOpen ||
      text.back() != kJsonObjectClose) {
    return false;
  }

  size_t position = 1;
  size_t object_depth = 1;
  while (position < text.size()) {
    while (position < text.size() &&
           (text[position] == ' ' || text[position] == '\t' ||
            text[position] == '\r' || text[position] == '\n')) {
      ++position;
    }
    if (position >= text.size()) {
      break;
    }
    if (text[position] == kJsonObjectClose) {
      --object_depth;
      ++position;
      continue;
    }
    if (text[position] == kJsonObjectOpen) {
      ++object_depth;
      ++position;
      continue;
    }

    if (object_depth != 1 || text[position] != kJsonStringQuote) {
      ++position;
      continue;
    }

    const size_t key_start = ++position;
    bool escaped = false;
    while (position < text.size()) {
      if (escaped) {
        escaped = false;
      } else if (text[position] == kJsonEscape) {
        escaped = true;
      } else if (text[position] == kJsonStringQuote) {
        break;
      }
      ++position;
    }
    if (position >= text.size()) {
      return false;
    }

    const std::string key = text.substr(key_start, position - key_start);
    ++position;
    while (position < text.size() &&
           (text[position] == ' ' || text[position] == '\t' ||
            text[position] == '\r' || text[position] == '\n')) {
      ++position;
    }
    if (position >= text.size() || text[position++] != kJsonColon) {
      return false;
    }
    while (position < text.size() &&
           (text[position] == ' ' || text[position] == '\t' ||
            text[position] == '\r' || text[position] == '\n')) {
      ++position;
    }

    if (position >= text.size() || text[position] != kJsonStringQuote) {
      ++position;
      continue;
    }

    const size_t value_start = ++position;
    escaped = false;
    while (position < text.size()) {
      if (escaped) {
        escaped = false;
      } else if (text[position] == kJsonEscape) {
        escaped = true;
      } else if (text[position] == kJsonStringQuote) {
        break;
      }
      ++position;
    }
    if (position >= text.size()) {
      return false;
    }

    const std::string value = text.substr(value_start, position - value_start);
    ++position;
    if (key == "type") {
      return value == "SYNC";
    }
  }
  return false;
}

/**
 * Generates a random WebSocket key for the client handshake.
 * @return A base64-encoded WebSocket key.
 */
std::string MakeWebSocketKey() {
  std::array<uint8_t, kWebSocketNonceSize> nonce{};
  std::random_device random;
  for (uint8_t& byte : nonce) {
    byte = static_cast<uint8_t>(random());
  }
  return Base64(nonce.data(), nonce.size());
}

/**
 * Performs the WebSocket client handshake with the server.
 * @param socket_fd The socket file descriptor.
 * @param url The parsed URL of the WebSocket server.
 * @return True if the handshake was successful, false otherwise.
 */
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
  if (!ReadHttpHeader(socket_fd, &response) ||
      response.find(kHttpSwitchingProtocols) == std::string::npos) {
    return false;
  }
  const auto digest = Sha1(key + kWebSocketGuid);
  return HeaderValue(response, "sec-websocket-accept") == Base64(digest.data(), digest.size());
}

/**
 * Sends a WebSocket frame from the client to the server.
 * @param socket_fd The socket file descriptor.
 * @param opcode The WebSocket opcode for the frame.
 * @param payload The payload data to send.
 * @param size The size of the payload data.
 * @return True if the frame was successfully sent, false otherwise.
 */
bool SendClientFrame(int socket_fd, uint8_t opcode, const uint8_t* payload, size_t size) {
  if (size > kMaxWebSocketPayloadBytes) {
    return false;
  }
  std::array<uint8_t, kWebSocketMaskSize> mask{};
  std::random_device random;
  for (uint8_t& byte : mask) {
    byte = static_cast<uint8_t>(random());
  }

  std::vector<uint8_t> frame;
  frame.reserve(size + kWebSocketFrameHeaderReserve);
  frame.push_back(static_cast<uint8_t>(kWebSocketFinalFrameFlag | opcode));
  if (size < kWebSocketPayloadLength16Bit) {
    frame.push_back(static_cast<uint8_t>(kWebSocketMaskedFlag | size));
  } else if (size <= kWebSocketMax16BitPayload) {
    frame.push_back(kWebSocketMaskedFlag | kWebSocketPayloadLength16Bit);
    frame.push_back(static_cast<uint8_t>(size >> kBitsPerByte));
    frame.push_back(static_cast<uint8_t>(size));
  } else {
    frame.push_back(kWebSocketMaskedFlag | kWebSocketPayloadLength64Bit);
    const uint64_t length = size;
    for (int shift = 56; shift >= 0; shift -= kBitsPerByte) {
      frame.push_back(static_cast<uint8_t>(length >> shift));
    }
  }
  frame.insert(frame.end(), mask.begin(), mask.end());
  for (size_t index = 0; index < size; ++index) {
    frame.push_back(payload[index] ^ mask[index % mask.size()]);
  }
  return SendAll(socket_fd, frame.data(), frame.size());
}

/**
 * Represents a client for the soft microphone WebSocket service.
 * Provides methods to open, close, and read audio data from the service.
 */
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

  /**
   * Opens the soft microphone client for capturing audio.
   * Clears any previously buffered audio and marks the client as opened.
   */
  void Open() {
    std::lock_guard<std::mutex> lock(mutex_);
    audio_.clear();
    opened_ = true;
  }

  /**
   * Closes the soft microphone client.
   * Marks the client as closed and clears any buffered audio.
   */
  void Close() {
    std::lock_guard<std::mutex> lock(mutex_);
    opened_ = false;
    audio_.clear();
  }

  /**
   * Reads audio data from the soft microphone client.
   * @param output The buffer to store the audio data.
   * @param capacity The maximum number of bytes to read.
   * @return The number of bytes actually read.
   */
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
  /**
   * Connects to the specified WebSocket URL.
   * @param url The parsed WebSocket URL to connect to.
   * @return The connected socket file descriptor, or -1 on failure.
   */
  int Connect(const ParsedUrl& url) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* addresses = nullptr;
    const int resolve_result = getaddrinfo(url.host.c_str(), url.port.c_str(), &hints, &addresses);
    if (resolve_result != 0) {
      if (SoftMicLogEnabled(kSoftMicLogDebug)) {
        SB_LOG(INFO) << kLogTag << "Address lookup failed for " << url_ << ": " << gai_strerror(resolve_result);
      }
      return -1;
    }
    int connected_fd = -1;
    for (addrinfo* address = addresses; address != nullptr; address = address->ai_next) {
      const int fd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
      if (fd < 0) {
        const int socket_error = errno;
        if (SoftMicLogEnabled(kSoftMicLogDebug)) {
          SB_LOG(INFO) << kLogTag << "Socket creation failed for " << url_ << ": " << std::strerror(socket_error);
        }
        continue;
      }
      if (connect(fd, address->ai_addr, address->ai_addrlen) == 0) {
        const int no_delay = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &no_delay, sizeof(no_delay));
        connected_fd = fd;
        break;
      }
      const int connect_error = errno;
      if (SoftMicLogEnabled(kSoftMicLogDebug)) {
        SB_LOG(INFO) << kLogTag << "TCP connection failed for " << url_ << ": " << std::strerror(connect_error);
      }
      close(fd);
    }
    freeaddrinfo(addresses);
    return connected_fd;
  }

  /**
   * Parses one complete WebSocket frame and updates the microphone audio or control state.
   * @param fd The socket file descriptor to read from.
   * @return True if the frame was successfully received and processed, false otherwise.
   */
  bool ReceiveFrame(int fd) {
    uint8_t header[2];
    if (!ReadExact(fd, header, sizeof(header))) {
      return false;
    }
    const bool final = (header[0] & kWebSocketFinalFrameFlag) != 0;
    const uint8_t opcode = header[0] & kWebSocketOpcodeMask;
    const bool masked = (header[1] & kWebSocketMaskedFlag) != 0;
    uint64_t size = header[1] & kWebSocketPayloadLengthMask;
    if (!final || (header[0] & kWebSocketReservedFlagsMask) != 0) {
      return false;
    }
    // WebSocket lengths are always encoded most-significant byte first.
    if (size == kWebSocketPayloadLength16Bit) {
      uint8_t extended[kWebSocket16BitLengthSize];
      if (!ReadExact(fd, extended, sizeof(extended))) {
        return false;
      }
      size = (static_cast<uint64_t>(extended[0]) << kBitsPerByte) | extended[1];
      if (size < kWebSocketPayloadLength16Bit) {
        return false;
      }
    } else if (size == kWebSocketPayloadLength64Bit) {
      uint8_t extended[kWebSocket64BitLengthSize];
      if (!ReadExact(fd, extended, sizeof(extended))) {
        return false;
      }
      if ((extended[0] & kWebSocket64BitLengthMSBMask) != 0) {
        return false;
      }
      size = 0;
      for (uint8_t byte : extended) {
        if (size > (std::numeric_limits<uint64_t>::max() >> kBitsPerByte)) {
          return false;
        }
        size = (size << kBitsPerByte) | byte;
      }
      if (size < kWebSocketMin64BitPayload) {
        return false;
      }
    }
    if (size > kMaxWebSocketPayloadBytes ||
        (opcode >= kWebSocketOpcodeClose &&
         size > kWebSocketControlPayloadMax)) {
      return false;
    }
    std::array<uint8_t, kWebSocketMaskSize> mask{};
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

    // Binary frames append raw 16 kHz PCM bytes to the bounded microphone buffer.
    if (opcode == kWebSocketOpcodeBinary) {
      ++audio_rx_frames_;
      audio_rx_bytes_ += payload.size();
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
    } else if (opcode == kWebSocketOpcodeClose) {
      SendClientFrame(fd, kWebSocketOpcodeClose, payload.data(), payload.size());
      return false;
    } else if (opcode == kWebSocketOpcodePing) {
      return SendClientFrame(fd, kWebSocketOpcodePong, payload.data(), payload.size());
    } else if (opcode == kWebSocketOpcodeText) {
      // A SYNC frame marks a lifecycle or upstream-state boundary, so stale audio is discarded.
      if (IsSyncMessage(payload)) {
        std::lock_guard<std::mutex> lock(mutex_);
        audio_.clear();
        if (SoftMicLogEnabled(kSoftMicLogDebug)) {
          SB_LOG(INFO) << kLogTag << "Received SoftMic SYNC; cleared buffered audio";
        }
      } else if (SoftMicLogEnabled(kSoftMicLogDebug)) {
        SB_LOG(INFO) << kLogTag << "Ignoring unrecognized SoftMic text frame";
      }
    } else if (opcode != kWebSocketOpcodePong) {
      return false;
    }
    return true;
  }

  /**
   * Main loop for the soft microphone client.
   * Handles connection, handshake, and frame reception.
   * Implements reconnection logic with exponential backoff.
   */
  void Run() {
    ParsedUrl parsed;
    if (!ParseUrl(url_, &parsed)) {
      if (SoftMicLogEnabled(kSoftMicLogError)) {
        SB_LOG(ERROR) << kLogTag << "Invalid SB_SOFTMIC_URL; expected ws://host:port/path";
      }
      return;
    }
    uint32_t retry_ms = kRetryInitialMs;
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
          audio_rx_frames_ = 0;
          audio_rx_bytes_ = 0;
          if (SoftMicLogEnabled(kSoftMicLogInfo)) {
            SB_LOG(INFO) << kLogTag << "Connected to softmic-daemon at " << url_;
          }
          static const uint8_t sync_request[] = "{\"type\":\"SYNC_REQ\",\"version\":1}";
          if (!SendClientFrame(fd, kWebSocketOpcodeText,
                               sync_request, sizeof(sync_request) - 1) &&
              SoftMicLogEnabled(kSoftMicLogWarning)) {
            SB_LOG(WARNING) << kLogTag << "Failed to send SYNC_REQ";
          }
          retry_ms = kRetryInitialMs;
          while (running_.load() && ReceiveFrame(fd)) {
          }
          if (SoftMicLogEnabled(kSoftMicLogInfo)) {
            SB_LOG(WARNING) << kLogTag << "Session: Rx frames=" << audio_rx_frames_ << " Rx bytes=" << audio_rx_bytes_;
          }
          if (running_.load() && SoftMicLogEnabled(kSoftMicLogInfo)) {
            SB_LOG(INFO) << kLogTag << "Disconnected from softmic-daemon";
          }
        } else if (SoftMicLogEnabled(kSoftMicLogWarning)) {
          SB_LOG(WARNING) << kLogTag << "WebSocket handshake failed at " << url_;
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
        SB_LOG(INFO) << kLogTag << "Connect failed; retrying in " << retry_ms << " ms";
      }
      // Reconnect with bounded exponential backoff to avoid connection storms.
      for (uint32_t elapsed = 0; running_.load() && elapsed < retry_ms;
           elapsed += kRetryStepMs) {
        usleep(kRetrySleepUs);
      }
      retry_ms = std::min(retry_ms * 2, kRetryMaximumMs);
    }
  }

  std::string url_;
  int socket_fd_;
  std::atomic<bool> running_;
  std::mutex socket_mutex_;
  std::mutex mutex_;
  std::deque<uint8_t> audio_;
  bool opened_;
  uint64_t audio_rx_frames_ = 0;
  uint64_t audio_rx_bytes_ = 0;
  std::thread worker_;
};

/**
 * Implementation of SbMicrophone using SoftMicClient.
 * Provides methods to open, close, and read from the soft microphone.
 */
class SbMicrophoneImpl : public SbMicrophonePrivate {
 public:
  explicit SbMicrophoneImpl(int buffer_size_bytes)
  : buffer_size_bytes_(buffer_size_bytes), client_() {}

  /**
   * Opens the soft microphone for capturing audio.
   * @return True if the microphone was successfully opened, false otherwise.
   */
  bool Open() override {
    client_.Open();
    return true;
  }

  /**
   * Closes the soft microphone.
   * @return True if the microphone was successfully closed, false otherwise.
   */
  bool Close() override {
    client_.Close();
    return true;
  }

  /**
   * Reads audio data from the soft microphone.
   * @param out_audio_data Pointer to the buffer where audio data will be stored.
   * @param audio_data_size Size of the buffer in bytes.
   * @return Number of bytes read, or 0 if the read size is below the minimum.
   */
  int Read(void* out_audio_data, int audio_data_size) override {
    if (audio_data_size < kMinReadSizeBytes) {
      if (SoftMicLogEnabled(kSoftMicLogWarning)) {
        SB_LOG(WARNING) << kLogTag << "Read size below minimum: " << audio_data_size;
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

/**
 * Retrieves the list of available microphones.
 * @param out_info_array Pointer to the array where microphone info will be stored.
 * @param info_array_size Size of the array.
 * @return Number of available microphones.
 */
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

/**
 * Checks if the specified sample rate is supported by the microphone.
 * @param id Microphone ID.
 * @param sample_rate_in_hz Sample rate in Hz.
 * @return True if the sample rate is supported, false otherwise.
 */
bool SbMicrophonePrivate::IsMicrophoneSampleRateSupported(SbMicrophoneId id,
                                                          int sample_rate_in_hz) {
  return SbMicrophoneIdIsValid(id) && id == kMicrophoneId &&
         sample_rate_in_hz == kSampleRateInHz;
}

/**
 * Creates a microphone instance with the specified parameters.
 * @param id Microphone ID.
 * @param sample_rate_in_hz Sample rate in Hz.
 * @param buffer_size_bytes Size of the audio buffer in bytes.
 * @return Handle to the created microphone, or kSbMicrophoneInvalid on failure.
 */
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

/**
 * Destroys the specified microphone instance.
 * @param microphone Handle to the microphone to be destroyed.
 */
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

// ============================================================================
// Forward declarations for implementation functions
// ============================================================================

SbMicrophone CreateMicrophoneImpl(SbMicrophoneId id,
                                 int sample_rate_in_hz,
                                 int buffer_size_bytes);
void DestroyMicrophoneImpl(SbMicrophone microphone);
bool CloseMicrophoneImpl(SbMicrophone microphone);
bool OpenMicrophoneImpl(SbMicrophone microphone);
int ReadMicrophoneImpl(SbMicrophone microphone, void* out_data, int data_size);
bool IsSampleRateSupportedImpl(SbMicrophoneId id, int sample_rate_in_hz);
int GetAvailableImpl(SbMicrophoneInfo* out_info_array, int info_array_size);

// ============================================================================
// Conditional implementation selection
// ============================================================================

#ifdef POC_MICROPHONE

SbMicrophone CreateMicrophoneImpl(SbMicrophoneId id,
                                 int sample_rate_in_hz,
                                 int buffer_size_bytes) {
  return SbMicrophonePrivate::CreateMicrophone(id, sample_rate_in_hz, buffer_size_bytes);
}

void DestroyMicrophoneImpl(SbMicrophone microphone) {
  SbMicrophonePrivate::DestroyMicrophone(microphone);
}

bool CloseMicrophoneImpl(SbMicrophone microphone) {
  if (!SbMicrophoneIsValid(microphone)) {
    return false;
  }
  microphone->Close();
  return true;
}

bool OpenMicrophoneImpl(SbMicrophone microphone) {
  if (!SbMicrophoneIsValid(microphone)) {
    return false;
  }
  microphone->Open();
  return true;
}

int ReadMicrophoneImpl(SbMicrophone microphone, void* out_data, int data_size) {
  if (!SbMicrophoneIsValid(microphone)) {
    return 0;
  }
  return microphone->Read(out_data, data_size);
}

bool IsSampleRateSupportedImpl(SbMicrophoneId id, int sample_rate_in_hz) {
  return SbMicrophonePrivate::IsMicrophoneSampleRateSupported(id, sample_rate_in_hz);
}

int GetAvailableImpl(SbMicrophoneInfo* out_info_array, int info_array_size) {
  if (info_array_size <= 0) {
    return 1;
  }
  if (out_info_array == nullptr) {
    return 0;
  }
  out_info_array[0].id = kMicrophoneId;
  strncpy(out_info_array[0].label, kMicrophoneLabel, sizeof(out_info_array[0].label) - 1);
  out_info_array[0].label[sizeof(out_info_array[0].label) - 1] = '\0';
  return 1;
}

#else // !POC_MICROPHONE

// Return values and behavior are the same as starboard stub implementation.
SbMicrophone CreateMicrophoneImpl(SbMicrophoneId id,
                                 int sample_rate_in_hz,
                                 int buffer_size_bytes) {
  return kSbMicrophoneInvalid;
}

void DestroyMicrophoneImpl(SbMicrophone microphone) {}

bool CloseMicrophoneImpl(SbMicrophone microphone) { return false; }

bool OpenMicrophoneImpl(SbMicrophone microphone) { return false; }

int ReadMicrophoneImpl(SbMicrophone microphone, void* out_data, int data_size) {
  return -1;
}

bool IsSampleRateSupportedImpl(SbMicrophoneId id, int sample_rate_in_hz) {
  return false;
}

int GetAvailableImpl(SbMicrophoneInfo* out_info_array, int info_array_size) {
  return 0;
}

#endif // !POC_MICROPHONE

// ============================================================================
// Starboard API wrappers
// ============================================================================

extern "C" {

SbMicrophone SbMicrophoneCreate(SbMicrophoneId id,
                                int sample_rate_in_hz,
                                int buffer_size_bytes) {
  return CreateMicrophoneImpl(id, sample_rate_in_hz, buffer_size_bytes);
}

void SbMicrophoneDestroy(SbMicrophone microphone) {
  DestroyMicrophoneImpl(microphone);
}

bool SbMicrophoneClose(SbMicrophone microphone) {
  return CloseMicrophoneImpl(microphone);
}

bool SbMicrophoneOpen(SbMicrophone microphone) {
  return OpenMicrophoneImpl(microphone);
}

int SbMicrophoneRead(SbMicrophone microphone, void* out_data, int data_size) {
  return ReadMicrophoneImpl(microphone, out_data, data_size);
}

bool SbMicrophoneIsSampleRateSupported(SbMicrophoneId id, int sample_rate_in_hz) {
  return IsSampleRateSupportedImpl(id, sample_rate_in_hz);
}

int SbMicrophoneGetAvailable(SbMicrophoneInfo* out_info_array, int info_array_size) {
  return GetAvailableImpl(out_info_array, info_array_size);
}

}  // extern "C"
