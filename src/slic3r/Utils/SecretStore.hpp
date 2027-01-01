#pragma once

#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r {

// The app's secrets: API keys, tokens and passwords that must not sit in the configuration file.
//
// A secret is looked up by name, first in the environment and then in one encrypted file. The environment
// variable of "models.cults.api_key" is ORCA_SECRET_MODELS_CULTS_API_KEY; it is only ever read. The file holds
// every stored secret as one AES-256-GCM message. Its key is 32 random bytes kept in the system keychain, or given
// in ORCA_SECRETS_KEY on a machine that has none.
//
// Every member may be called from any thread. The first use reads the keychain, which can take a while or ask a
// question, so callers that must not wait do it away from the UI thread.
class SecretStore
{
public:
    using Key = std::vector<unsigned char>;
    // The file's key. With `create`, a provider that has none makes one and keeps it. Empty: there is no key.
    using KeyProvider = std::function<Key(bool create)>;
    // The value of an environment variable, none when it is not set.
    using Environment = std::function<std::optional<std::string>(const std::string& variable)>;

    // `environment` left empty reads the process's own.
    SecretStore(std::string file, KeyProvider key_provider, Environment environment = {});

    // The store in the configuration folder, with its key in the keychain.
    static SecretStore& instance();

    // The secret, from the environment if it is set there, else from the file. None: not set, or the file can't be read.
    std::optional<std::string> get(const std::string& name);
    bool                       has(const std::string& name) { return get(name).has_value(); }
    // True when the environment gives the secret, so that storing another value would change nothing.
    bool from_environment(const std::string& name) const;
    // Stores the secret in the file, or removes it with an empty value. False when the name is not valid or the
    // file could not be written; the stored secrets are then as they were.
    bool set(const std::string& name, const std::string& value);
    bool erase(const std::string& name) { return set(name, std::string()); }

    // Names are lower-case letters, digits, '.', '_' and '-', at most 100 of them.
    static bool        valid_name(const std::string& name);
    static std::string environment_variable(const std::string& name);

    // ORCA_SECRETS_KEY if set (64 hex digits, or any other text, which is hashed), else the system keychain.
    static KeyProvider default_key_provider();
    static constexpr size_t KEY_SIZE = 32;

private:
    // Reads the file once. False when there is a file that this key does not open.
    bool load();
    bool save(const std::map<std::string, std::string>& secrets);

    const std::string                  m_file;
    const KeyProvider                  m_key_provider;
    const Environment                  m_environment;
    std::mutex                         m_mutex;
    bool                               m_loaded{false};
    bool                               m_unreadable{false};
    Key                                m_key;
    std::map<std::string, std::string> m_secrets;
};

} // namespace Slic3r
