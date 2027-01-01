#include "SecretStore.hpp"

#include "libslic3r/Utils.hpp"
#include "libslic3r_version.h"

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include <wx/secretstore.h>
#include <wx/string.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <iterator>
#include <memory>
#include <sstream>
#include <system_error>
#include <utility>

namespace Slic3r {

namespace {

constexpr int IV_SIZE  = 12;
constexpr int TAG_SIZE = 16;
constexpr const char* KEY_VARIABLE = "ORCA_SECRETS_KEY";

std::string hex(const unsigned char* bytes, size_t count)
{
    static const char* digits = "0123456789abcdef";
    std::string        out;
    out.reserve(count * 2);
    for (size_t i = 0; i < count; ++i) {
        out += digits[bytes[i] >> 4];
        out += digits[bytes[i] & 15];
    }
    return out;
}

bool unhex(const std::string& text, std::vector<unsigned char>& out)
{
    if (text.size() % 2 != 0)
        return false;
    out.clear();
    out.reserve(text.size() / 2);
    for (size_t i = 0; i < text.size(); i += 2) {
        if (!std::isxdigit(static_cast<unsigned char>(text[i])) || !std::isxdigit(static_cast<unsigned char>(text[i + 1])))
            return false;
        out.push_back(static_cast<unsigned char>(std::stoi(text.substr(i, 2), nullptr, 16)));
    }
    return true;
}

using Cipher = std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>;

// iv, tag and text of an AES-256-GCM message, each in hex.
std::optional<nlohmann::json> encrypted(const std::string& plain, const SecretStore::Key& key)
{
    unsigned char iv[IV_SIZE], tag[TAG_SIZE];
    Cipher        ctx(EVP_CIPHER_CTX_new(), &EVP_CIPHER_CTX_free);
    if (!ctx || RAND_bytes(iv, IV_SIZE) != 1)
        return std::nullopt;
    std::vector<unsigned char> text(plain.size() + 16);
    int                        written = 0, last = 0;
    if (EVP_EncryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, key.data(), iv) != 1 ||
        EVP_EncryptUpdate(ctx.get(), text.data(), &written, reinterpret_cast<const unsigned char*>(plain.data()), int(plain.size())) != 1 ||
        EVP_EncryptFinal_ex(ctx.get(), text.data() + written, &last) != 1 ||
        EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_GET_TAG, TAG_SIZE, tag) != 1)
        return std::nullopt;
    return nlohmann::json{{"version", 1}, {"iv", hex(iv, IV_SIZE)}, {"tag", hex(tag, TAG_SIZE)}, {"data", hex(text.data(), size_t(written + last))}};
}

std::optional<std::string> decrypted(const nlohmann::json& message, const SecretStore::Key& key)
{
    std::vector<unsigned char> iv, tag, text;
    if (!message.is_object() || message.value("version", 0) != 1 || !unhex(message.value("iv", std::string()), iv) ||
        !unhex(message.value("tag", std::string()), tag) || !unhex(message.value("data", std::string()), text) || iv.size() != IV_SIZE ||
        tag.size() != TAG_SIZE)
        return std::nullopt;
    Cipher                     ctx(EVP_CIPHER_CTX_new(), &EVP_CIPHER_CTX_free);
    std::vector<unsigned char> plain(text.size() + 16);
    int                        written = 0, last = 0;
    if (!ctx || EVP_DecryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, key.data(), iv.data()) != 1 ||
        EVP_DecryptUpdate(ctx.get(), plain.data(), &written, text.data(), int(text.size())) != 1 ||
        EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG, TAG_SIZE, tag.data()) != 1 ||
        EVP_DecryptFinal_ex(ctx.get(), plain.data() + written, &last) != 1)
        return std::nullopt;
    return std::string(reinterpret_cast<const char*>(plain.data()), size_t(written + last));
}

std::optional<std::string> process_environment(const std::string& variable)
{
    const char* value = std::getenv(variable.c_str());
    return value != nullptr && *value != '\0' ? std::optional<std::string>(value) : std::nullopt;
}

} // namespace

SecretStore::SecretStore(std::string file, KeyProvider key_provider, Environment environment)
    : m_file(std::move(file)), m_key_provider(std::move(key_provider)), m_environment(environment ? std::move(environment) : process_environment)
{}

SecretStore& SecretStore::instance()
{
    static SecretStore store((boost::filesystem::path(data_dir()) / "secrets.json").string(), default_key_provider());
    return store;
}

bool SecretStore::valid_name(const std::string& name)
{
    return !name.empty() && name.size() <= 100 && std::all_of(name.begin(), name.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
    });
}

std::string SecretStore::environment_variable(const std::string& name)
{
    std::string variable = "ORCA_SECRET_";
    std::transform(name.begin(), name.end(), std::back_inserter(variable),
                   [](unsigned char c) { return std::isalnum(c) ? char(std::toupper(c)) : '_'; });
    return variable;
}

bool SecretStore::from_environment(const std::string& name) const
{
    return valid_name(name) && m_environment(environment_variable(name)).has_value();
}

std::optional<std::string> SecretStore::get(const std::string& name)
{
    if (!valid_name(name))
        return std::nullopt;
    if (std::optional<std::string> given = m_environment(environment_variable(name)))
        return given;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!load())
        return std::nullopt;
    const auto found = m_secrets.find(name);
    return found == m_secrets.end() ? std::nullopt : std::optional<std::string>(found->second);
}

bool SecretStore::set(const std::string& name, const std::string& value)
{
    if (!valid_name(name))
        return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    // A file this key does not open is left as it is: writing would destroy what it holds.
    if (!load())
        return false;
    std::map<std::string, std::string> secrets = m_secrets;
    if (value.empty())
        secrets.erase(name);
    else
        secrets[name] = value;
    if (secrets == m_secrets)
        return true;
    if (!save(secrets))
        return false;
    m_secrets = std::move(secrets);
    return true;
}

bool SecretStore::load()
{
    if (m_loaded)
        return !m_unreadable;
    m_loaded = true;
    boost::system::error_code ec;
    if (!boost::filesystem::exists(m_file, ec))
        return true;
    boost::nowide::ifstream in(m_file, std::ios::binary);
    std::stringstream       text;
    text << in.rdbuf();
    m_key = m_key_provider ? m_key_provider(false) : Key();
    const std::optional<std::string> plain = m_key.size() == KEY_SIZE ?
        decrypted(nlohmann::json::parse(text.str(), nullptr, false), m_key) : std::nullopt;
    const nlohmann::json secrets = plain ? nlohmann::json::parse(*plain, nullptr, false) : nlohmann::json();
    if (!secrets.is_object()) {
        BOOST_LOG_TRIVIAL(warning) << "Secrets: " << m_file << " can't be read with the key at hand. It is left as it is.";
        m_unreadable = true;
        return false;
    }
    for (const auto& [name, value] : secrets.items())
        if (value.is_string() && valid_name(name))
            m_secrets[name] = value.get<std::string>();
    return true;
}

bool SecretStore::save(const std::map<std::string, std::string>& secrets)
{
    if (m_key.size() != KEY_SIZE)
        m_key = m_key_provider ? m_key_provider(true) : Key();
    if (m_key.size() != KEY_SIZE) {
        BOOST_LOG_TRIVIAL(warning) << "Secrets: no key to store them with. Set " << KEY_VARIABLE << " where there is no keychain.";
        return false;
    }
    const std::optional<nlohmann::json> message = encrypted(nlohmann::json(secrets).dump(), m_key);
    if (!message)
        return false;
    if (const std::error_code failed = write_file_atomically(m_file, message->dump(1) + "\n")) {
        BOOST_LOG_TRIVIAL(warning) << "Secrets: could not write " << m_file << ": " << failed.message();
        return false;
    }
    // Nobody but the owner, where the system has such permissions.
    boost::system::error_code ec;
    boost::filesystem::permissions(m_file, boost::filesystem::owner_read | boost::filesystem::owner_write, ec);
    return true;
}

SecretStore::KeyProvider SecretStore::default_key_provider()
{
    return [](bool create) -> Key {
        if (const std::optional<std::string> given = process_environment(KEY_VARIABLE)) {
            Key key;
            if (given->size() == KEY_SIZE * 2 && unhex(*given, key))
                return key;
            key.resize(SHA256_DIGEST_LENGTH);
            SHA256(reinterpret_cast<const unsigned char*>(given->data()), given->size(), key.data());
            return key;
        }
        const wxString service = wxString::FromUTF8(SLIC3R_APP_KEY "/Secrets");
        wxSecretStore  keychain = wxSecretStore::GetDefault();
        if (!keychain.IsOk()) {
            BOOST_LOG_TRIVIAL(warning) << "Secrets: the system keychain is not available.";
            return {};
        }
        wxString      user;
        wxSecretValue stored;
        Key           key;
        if (keychain.Load(service, user, stored) && stored.IsOk() &&
            unhex(std::string(static_cast<const char*>(stored.GetData()), stored.GetSize()), key) && key.size() == KEY_SIZE)
            return key;
        if (!create)
            return {};
        key.assign(KEY_SIZE, 0);
        if (RAND_bytes(key.data(), int(KEY_SIZE)) != 1)
            return {};
        const std::string text = hex(key.data(), key.size());
        if (!keychain.Save(service, "secrets-key", wxSecretValue(text.size(), text.data()))) {
            BOOST_LOG_TRIVIAL(warning) << "Secrets: the key could not be kept in the system keychain.";
            return {};
        }
        return key;
    };
}

} // namespace Slic3r
