#include "shared/digest_service.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <limits>
#include <memory>
#include <string_view>
#include <vector>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <argon2.h>

namespace edgefleet::shared {
namespace {

std::string hexEncode(const unsigned char* bytes, std::size_t length) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string output(length * 2, '0');
  for (std::size_t index = 0; index < length; ++index) {
    output[index * 2] = digits[(bytes[index] >> 4U) & 0x0fU];
    output[index * 2 + 1] = digits[bytes[index] & 0x0fU];
  }
  return output;
}

std::optional<std::vector<unsigned char>> hexDecode(std::string_view value) {
  if (value.size() % 2 != 0) return std::nullopt;
  std::vector<unsigned char> bytes;
  bytes.reserve(value.size() / 2);
  for (std::size_t index = 0; index < value.size(); index += 2) {
    const auto high = value[index];
    const auto low = value[index + 1];
    const auto nibble = [](char character) -> int {
      if (character >= '0' && character <= '9') return character - '0';
      if (character >= 'a' && character <= 'f') return character - 'a' + 10;
      if (character >= 'A' && character <= 'F') return character - 'A' + 10;
      return -1;
    };
    const auto highValue = nibble(high);
    const auto lowValue = nibble(low);
    if (highValue < 0 || lowValue < 0) return std::nullopt;
    bytes.push_back(static_cast<unsigned char>((highValue << 4) | lowValue));
  }
  return bytes;
}

bool deriveSecretKey(std::string_view material, std::array<unsigned char, 32>& key) {
  unsigned int length = 0;
  return EVP_Digest(material.data(), material.size(), key.data(), &length, EVP_sha256(), nullptr) == 1 && length == key.size();
}

struct CleanseGuard {
  void* ptr;
  std::size_t size;
  CleanseGuard(void* p, std::size_t s) noexcept : ptr(p), size(s) {}
  ~CleanseGuard() noexcept {
    if (ptr != nullptr && size > 0) OPENSSL_cleanse(ptr, size);
  }
  CleanseGuard(const CleanseGuard&) = delete;
  CleanseGuard& operator=(const CleanseGuard&) = delete;
};

using CipherContextPtr = std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>;

}  // namespace

std::string DigestService::sha256Hex(std::string_view input) {
  std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
  unsigned int length = 0;
  EVP_MD_CTX* context = EVP_MD_CTX_new();
  if (context == nullptr) return {};
  const bool ok = EVP_DigestInit_ex(context, EVP_sha256(), nullptr) == 1 &&
                  EVP_DigestUpdate(context, input.data(), input.size()) == 1 &&
                  EVP_DigestFinal_ex(context, digest.data(), &length) == 1;
  EVP_MD_CTX_free(context);
  return ok ? hexEncode(digest.data(), length) : std::string{};
}

std::string DigestService::sha256File(const std::string& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) return {};
  std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
  std::vector<char> buffer(1024 * 1024);
  unsigned int length = 0;
  EVP_MD_CTX* context = EVP_MD_CTX_new();
  if (context == nullptr || EVP_DigestInit_ex(context, EVP_sha256(), nullptr) != 1) {
    if (context != nullptr) EVP_MD_CTX_free(context);
    return {};
  }
  while (input) {
    input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    const auto count = input.gcount();
    if (count > 0 && EVP_DigestUpdate(context, buffer.data(), static_cast<std::size_t>(count)) != 1) {
      EVP_MD_CTX_free(context);
      return {};
    }
  }
  if (!input.eof() || EVP_DigestFinal_ex(context, digest.data(), &length) != 1) {
    EVP_MD_CTX_free(context);
    return {};
  }
  EVP_MD_CTX_free(context);
  return hexEncode(digest.data(), length);
}

std::string DigestService::hmacSha256Hex(std::string_view key, std::string_view input) {
  if (key.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) return {};
  std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
  unsigned int length = 0;
  if (HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
           reinterpret_cast<const unsigned char*>(input.data()), input.size(), digest.data(), &length) == nullptr) {
    return {};
  }
  return hexEncode(digest.data(), length);
}

bool DigestService::constantTimeEqual(std::string_view left, std::string_view right) {
  if (left.size() == right.size()) {
    return left.empty() || CRYPTO_memcmp(left.data(), right.data(), left.size()) == 0;
  }
  const auto length = std::max(left.size(), right.size());
  volatile std::size_t difference = left.size() ^ right.size();
  for (std::size_t index = 0; index < length; ++index) {
    const auto a = index < left.size() ? static_cast<unsigned char>(left[index]) : 0U;
    const auto b = index < right.size() ? static_cast<unsigned char>(right[index]) : 0U;
    difference = difference | static_cast<std::size_t>(a ^ b);
  }
  return difference == 0;
}

std::string DigestService::randomToken(std::size_t bytes) {
  if (bytes == 0 || bytes > static_cast<std::size_t>((std::numeric_limits<int>::max)())) return {};
  std::vector<unsigned char> raw(bytes);
  if (RAND_bytes(raw.data(), static_cast<int>(raw.size())) != 1) return {};
  auto encoded = hexEncode(raw.data(), raw.size());
  OPENSSL_cleanse(raw.data(), raw.size());
  return encoded;
}

std::string DigestService::argon2idHash(std::string_view secret) {
  const auto salt = randomToken(16);
  if (salt.empty()) return {};
  std::array<char, 256> encoded{};
  const auto result = argon2id_hash_encoded(3, 65536, 1, secret.data(), secret.size(), salt.data(), salt.size(), 32, encoded.data(), encoded.size());
  return result == ARGON2_OK ? std::string(encoded.data()) : std::string{};
}

bool DigestService::argon2idVerify(std::string_view secret, std::string_view encodedHash) {
  if (encodedHash.empty() || encodedHash.find('\0') != std::string_view::npos) return false;
  // argon2id_verify expects a null-terminated C string; copy from string_view to avoid OOB reads.
  const std::string encoded(encodedHash);
  return argon2id_verify(encoded.c_str(), secret.data(), secret.size()) == ARGON2_OK;
}

std::string DigestService::encryptSecret(std::string_view keyMaterial, std::string_view plaintext) {
  if (keyMaterial.empty() || plaintext.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) return {};
  std::array<unsigned char, 32> key{};
  CleanseGuard keyGuard(key.data(), key.size());
  if (!deriveSecretKey(keyMaterial, key)) return {};
  std::array<unsigned char, 12> nonce{};
  if (RAND_bytes(nonce.data(), static_cast<int>(nonce.size())) != 1) return {};
  CipherContextPtr context(EVP_CIPHER_CTX_new(), &EVP_CIPHER_CTX_free);
  if (!context) return {};
  std::vector<unsigned char> encrypted(plaintext.size() + EVP_MAX_BLOCK_LENGTH);
  std::array<unsigned char, 16> tag{};
  int written = 0;
  int finalWritten = 0;
  const bool initialized = EVP_EncryptInit_ex(context.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
                           EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(nonce.size()), nullptr) == 1 &&
                           EVP_EncryptInit_ex(context.get(), nullptr, nullptr, key.data(), nonce.data()) == 1 &&
                           EVP_EncryptUpdate(context.get(), encrypted.data(), &written, reinterpret_cast<const unsigned char*>(plaintext.data()), static_cast<int>(plaintext.size())) == 1 &&
                           EVP_EncryptFinal_ex(context.get(), encrypted.data() + written, &finalWritten) == 1 &&
                           EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_GCM_GET_TAG, static_cast<int>(tag.size()), tag.data()) == 1;
  if (!initialized) return {};
  encrypted.resize(static_cast<std::size_t>(written + finalWritten));
  std::string result = "v1:" + hexEncode(nonce.data(), nonce.size()) + hexEncode(encrypted.data(), encrypted.size()) + hexEncode(tag.data(), tag.size());
  return result;
}

std::optional<std::string> DigestService::decryptSecret(std::string_view keyMaterial, std::string_view ciphertext) {
  if (keyMaterial.empty() || !ciphertext.starts_with("v1:")) return std::nullopt;
  const auto encoded = hexDecode(ciphertext.substr(3));
  if (!encoded.has_value() || encoded->size() < 12 + 16) return std::nullopt;
  const auto& bytes = *encoded;
  const auto encryptedLength = bytes.size() - 12 - 16;
  if (encryptedLength > static_cast<std::size_t>((std::numeric_limits<int>::max)())) return std::nullopt;
  std::array<unsigned char, 32> key{};
  CleanseGuard keyGuard(key.data(), key.size());
  if (!deriveSecretKey(keyMaterial, key)) return std::nullopt;
  const auto nonce = bytes.data();
  const auto encrypted = bytes.data() + 12;
  const auto tag = bytes.data() + 12 + encryptedLength;
  CipherContextPtr context(EVP_CIPHER_CTX_new(), &EVP_CIPHER_CTX_free);
  if (!context) return std::nullopt;
  std::vector<unsigned char> plaintext(encryptedLength + EVP_MAX_BLOCK_LENGTH);
  CleanseGuard plaintextGuard(plaintext.data(), plaintext.size());
  int written = 0;
  int finalWritten = 0;
  const bool valid = EVP_DecryptInit_ex(context.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
                     EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) == 1 &&
                     EVP_DecryptInit_ex(context.get(), nullptr, nullptr, key.data(), nonce) == 1 &&
                     EVP_DecryptUpdate(context.get(), plaintext.data(), &written, encrypted, static_cast<int>(encryptedLength)) == 1 &&
                     EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_GCM_SET_TAG, 16, const_cast<unsigned char*>(tag)) == 1 &&
                     EVP_DecryptFinal_ex(context.get(), plaintext.data() + written, &finalWritten) == 1;
  if (!valid) return std::nullopt;
  return std::string(reinterpret_cast<const char*>(plaintext.data()), static_cast<std::size_t>(written + finalWritten));
}

}  // namespace edgefleet::shared
