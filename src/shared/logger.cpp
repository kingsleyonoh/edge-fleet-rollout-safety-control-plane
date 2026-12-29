#include "shared/logger.hpp"

#include <algorithm>
#include <cctype>
#include <iostream>
#include <mutex>
#include <string>

#include "shared/canonical_json.hpp"

#if defined(EDGEFLEET_HAS_SPDLOG)
#include <spdlog/spdlog.h>
#endif

namespace edgefleet::shared {
namespace {

std::mutex loggerMutex;
bool jsonFormat = true;
int minimumLevel = 2;

int levelRank(std::string_view level) {
  if (level == "trace") return 0;
  if (level == "debug") return 1;
  if (level == "info") return 2;
  if (level == "warn") return 3;
  return 4;
}

bool sensitiveKey(std::string_view key) {
  std::string lower(key);
  std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char value) { return static_cast<char>(std::tolower(value)); });
  return lower.find("secret") != std::string::npos || lower.find("token") != std::string::npos || lower.find("password") != std::string::npos ||
         lower.find("passphrase") != std::string::npos || lower.find("api_key") != std::string::npos || lower.find("apikey") != std::string::npos ||
         lower.find("api-key") != std::string::npos || lower.find("credential") != std::string::npos || lower.find("ciphertext") != std::string::npos ||
         lower.find("private_key") != std::string::npos || lower.find("private-key") != std::string::npos || lower.find("privatekey") != std::string::npos ||
         lower.find("authorization") != std::string::npos || lower.find("cookie") != std::string::npos || lower.find("bearer") != std::string::npos ||
         lower.find("signature") != std::string::npos || lower.find("key_hash") != std::string::npos || lower.find("hmac") != std::string::npos ||
         lower.find("database_url") != std::string::npos || lower == "dsn" || lower.ends_with("_dsn");
}

bool isSchemeChar(unsigned char value) {
  return std::isalnum(value) != 0 || value == '+' || value == '-' || value == '.';
}

bool isAuthorityDelimiter(char value) {
  return value == '/' || value == '?' || value == '#' || value == ' ' || value == '\t' || value == '\r' ||
         value == '\n' || value == '"' || value == '\'' || value == ')' || value == ']' || value == '>' || value == ',';
}

bool isTokenDelimiter(char value) {
  return value == ' ' || value == '\t' || value == '\r' || value == '\n' || value == '"' || value == '\'' ||
         value == ',' || value == ';' || value == ')' || value == ']' || value == '}';
}

std::string redactUrlUserInfo(std::string_view input) {
  std::string output;
  output.reserve(input.size());
  std::size_t cursor = 0;
  while (cursor < input.size()) {
    const auto sep = input.find("://", cursor);
    if (sep == std::string_view::npos) {
      output.append(input.substr(cursor));
      break;
    }
    std::size_t schemeStart = sep;
    while (schemeStart > cursor && isSchemeChar(static_cast<unsigned char>(input[schemeStart - 1]))) {
      --schemeStart;
    }
    const bool validScheme = schemeStart < sep &&
                             std::isalpha(static_cast<unsigned char>(input[schemeStart])) != 0 &&
                             (schemeStart == 0 || !isSchemeChar(static_cast<unsigned char>(input[schemeStart - 1])));
    const auto authStart = sep + 3;
    if (!validScheme || authStart >= input.size()) {
      output.append(input.substr(cursor, authStart - cursor));
      cursor = authStart;
      continue;
    }
    std::size_t authEnd = authStart;
    while (authEnd < input.size() && !isAuthorityDelimiter(input[authEnd])) ++authEnd;
    const auto authority = input.substr(authStart, authEnd - authStart);
    const auto atPos = authority.rfind('@');
    if (atPos != std::string_view::npos && authority.substr(0, atPos).find(':') != std::string_view::npos) {
      output.append(input.substr(cursor, authStart - cursor));
      output.append("[REDACTED]@");
      cursor = authStart + atPos + 1;
      continue;
    }
    output.append(input.substr(cursor, authEnd - cursor));
    cursor = authEnd;
  }
  return output;
}

std::string redactBearerTokens(std::string_view input) {
  static constexpr std::string_view kBearer = "bearer ";
  std::string lower(input);
  std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char value) { return static_cast<char>(std::tolower(value)); });
  std::string output;
  output.reserve(input.size());
  std::size_t cursor = 0;
  while (cursor < input.size()) {
    const auto match = lower.find(kBearer, cursor);
    if (match == std::string::npos) {
      output.append(input.substr(cursor));
      break;
    }
    const bool boundary = match == 0 || (std::isalnum(static_cast<unsigned char>(input[match - 1])) == 0 && input[match - 1] != '_');
    auto tokenStart = match + kBearer.size();
    while (tokenStart < input.size() && (input[tokenStart] == ' ' || input[tokenStart] == '\t')) ++tokenStart;
    if (!boundary || tokenStart >= input.size()) {
      output.append(input.substr(cursor, match + kBearer.size() - cursor));
      cursor = match + kBearer.size();
      continue;
    }
    auto tokenEnd = tokenStart;
    while (tokenEnd < input.size() && !isTokenDelimiter(input[tokenEnd])) ++tokenEnd;
    if (tokenEnd == tokenStart) {
      output.append(input.substr(cursor, tokenEnd - cursor));
      cursor = tokenEnd;
      continue;
    }
    output.append(input.substr(cursor, tokenStart - cursor));
    output.append("[REDACTED]");
    cursor = tokenEnd;
  }
  return output;
}

std::string redactStringValue(std::string_view raw) {
  std::string lower(raw);
  std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char value) { return static_cast<char>(std::tolower(value)); });
  if (lower.starts_with("bearer ") || raw.starts_with("edge_live_")) {
    return "[REDACTED]";
  }
  if (lower.starts_with("postgres://") || lower.starts_with("postgresql://")) {
    const auto authStart = raw.find("://") + 3;
    std::size_t authEnd = authStart;
    while (authEnd < raw.size() && !isAuthorityDelimiter(raw[authEnd])) ++authEnd;
    if (raw.substr(authStart, authEnd - authStart).find('@') != std::string_view::npos) {
      return "[REDACTED]";
    }
  }
  return redactBearerTokens(redactUrlUserInfo(raw));
}

Json redact(const Json& value, std::string_view key = {}) {
  if (!key.empty() && sensitiveKey(key)) return "[REDACTED]";
  if (value.is_string()) return redactStringValue(value.get<std::string>());
  if (value.is_object()) {
    Json result = Json::object();
    for (const auto& [childKey, childValue] : value.items()) result[childKey] = redact(childValue, childKey);
    return result;
  }
  if (value.is_array()) {
    Json result = Json::array();
    for (const auto& child : value) result.push_back(redact(child));
    return result;
  }
  return value;
}

}  // namespace

void Logger::configure(std::string_view level, std::string_view format) {
  std::lock_guard lock(loggerMutex);
  jsonFormat = format != "pretty";
  minimumLevel = levelRank(level);
#if defined(EDGEFLEET_HAS_SPDLOG)
  spdlog::set_pattern("%v");
  if (level == "trace") spdlog::set_level(spdlog::level::trace);
  else if (level == "debug") spdlog::set_level(spdlog::level::debug);
  else if (level == "warn") spdlog::set_level(spdlog::level::warn);
  else if (level == "error") spdlog::set_level(spdlog::level::err);
  else spdlog::set_level(spdlog::level::info);
#endif
}

void Logger::event(std::string_view level, std::string_view eventName, Json fields) {
  std::lock_guard lock(loggerMutex);
  if (levelRank(level) < minimumLevel) return;
  auto payload = redact(fields);
  if (!payload.is_object()) payload = Json{{"value", payload}};
  payload["event"] = eventName;
  payload["level"] = level;
  const auto serialized = jsonFormat ? CanonicalJson::serialize(payload) : std::string(eventName) + " " + payload.dump();
#if defined(EDGEFLEET_HAS_SPDLOG)
  if (level == "error") spdlog::error("{}", serialized);
  else if (level == "warn") spdlog::warn("{}", serialized);
  else if (level == "debug") spdlog::debug("{}", serialized);
  else spdlog::info("{}", serialized);
#else
  std::cerr << serialized << '\n';
#endif
}

}  // namespace edgefleet::shared
