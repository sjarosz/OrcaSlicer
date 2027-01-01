#include <catch2/catch_all.hpp>

#include "slic3r/Utils/SecretStore.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <map>
#include <optional>
#include <sstream>
#include <string>

using Slic3r::SecretStore;

namespace {

// A folder of its own for a test's secrets file, removed at the end.
struct SecretsFolder
{
    boost::filesystem::path folder = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("orca-secrets-%%%%%%%%");
    SecretsFolder() { boost::filesystem::create_directories(folder); }
    ~SecretsFolder()
    {
        boost::system::error_code ec;
        boost::filesystem::remove_all(folder, ec);
    }
    std::string file() const { return (folder / "secrets.json").string(); }
    std::string text() const
    {
        boost::nowide::ifstream in(file(), std::ios::binary);
        std::stringstream       out;
        out << in.rdbuf();
        return out.str();
    }
};

SecretStore::KeyProvider fixed_key(unsigned char fill)
{
    return [fill](bool) { return SecretStore::Key(SecretStore::KEY_SIZE, fill); };
}

SecretStore::Environment environment(std::map<std::string, std::string> variables = {})
{
    return [variables](const std::string& name) {
        const auto found = variables.find(name);
        return found == variables.end() ? std::nullopt : std::optional<std::string>(found->second);
    };
}

} // namespace

TEST_CASE("A stored secret is read back by a new store with the same key", "[SecretStore]")
{
    SecretsFolder folder;
    {
        SecretStore store(folder.file(), fixed_key(7), environment());
        REQUIRE(store.set("models.cults.api_key", "s3cret-value"));
    }
    SecretStore again(folder.file(), fixed_key(7), environment());
    CHECK(again.get("models.cults.api_key") == std::optional<std::string>("s3cret-value"));
    CHECK_FALSE(again.get("models.cults.username").has_value());
}

TEST_CASE("The secrets file does not hold a secret or its name in the clear", "[SecretStore]")
{
    SecretsFolder folder;
    SecretStore   store(folder.file(), fixed_key(7), environment());
    REQUIRE(store.set("models.cults.api_key", "s3cret-value"));
    const std::string text = folder.text();
    CHECK_FALSE(text.empty());
    CHECK(text.find("s3cret-value") == std::string::npos);
    CHECK(text.find("api_key") == std::string::npos);
}

TEST_CASE("A file written with another key is not read and not overwritten", "[SecretStore]")
{
    SecretsFolder folder;
    {
        SecretStore store(folder.file(), fixed_key(7), environment());
        REQUIRE(store.set("models.cults.api_key", "s3cret-value"));
    }
    const std::string before = folder.text();
    SecretStore       other(folder.file(), fixed_key(8), environment());
    CHECK_FALSE(other.get("models.cults.api_key").has_value());
    CHECK_FALSE(other.set("models.cults.api_key", "another"));
    CHECK(folder.text() == before);
}

TEST_CASE("An environment variable is used before the file", "[SecretStore]")
{
    SecretsFolder folder;
    {
        SecretStore store(folder.file(), fixed_key(7), environment());
        REQUIRE(store.set("models.cults.api_key", "from-file"));
    }
    SecretStore store(folder.file(), fixed_key(7), environment({{"ORCA_SECRET_MODELS_CULTS_API_KEY", "from-environment"}}));
    CHECK(store.get("models.cults.api_key") == std::optional<std::string>("from-environment"));
    CHECK(store.from_environment("models.cults.api_key"));
    CHECK_FALSE(store.from_environment("models.cults.username"));
}

TEST_CASE("A secret's environment variable is its name in capitals with underscores", "[SecretStore]")
{
    CHECK(SecretStore::environment_variable("models.my-site.api_key") == "ORCA_SECRET_MODELS_MY_SITE_API_KEY");
}

TEST_CASE("An erased secret is gone and the others stay", "[SecretStore]")
{
    SecretsFolder folder;
    SecretStore   store(folder.file(), fixed_key(7), environment());
    REQUIRE(store.set("a.one", "1"));
    REQUIRE(store.set("a.two", "2"));
    REQUIRE(store.erase("a.one"));
    SecretStore again(folder.file(), fixed_key(7), environment());
    CHECK_FALSE(again.has("a.one"));
    CHECK(again.get("a.two") == std::optional<std::string>("2"));
}

TEST_CASE("A secret is not stored without a key or under a name that is not valid", "[SecretStore]")
{
    SecretsFolder folder;
    SecretStore   keyless(folder.file(), [](bool) { return SecretStore::Key(); }, environment());
    CHECK_FALSE(keyless.set("a.one", "1"));
    CHECK_FALSE(boost::filesystem::exists(folder.file()));
    SecretStore store(folder.file(), fixed_key(7), environment());
    CHECK_FALSE(store.set("Not Valid", "1"));
    CHECK_FALSE(store.get("Not Valid").has_value());
}
