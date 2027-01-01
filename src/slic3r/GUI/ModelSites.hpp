#pragma once

#include <nlohmann/json_fwd.hpp>

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI {

// How the app signs in to a model-sharing site, best first. A site is signed in to by the first of these that it
// can do and that has what it needs.
enum class LoginMethod {
    OAuth2,    // a token the person granted in their browser
    ApiKey,    // a key the site gave the person
    Password,  // a user name and password the site's API takes
    Session,   // the person signed in on the site's own pages in the Models tab; only checked here
    Anonymous, // no account
};
const char* login_method_id(LoginMethod method);

// A model-sharing site the Models tab searches, and what it offers for signing in.
struct ModelSite
{
    enum class KeyStyle { None, Bearer, Basic, Header };

    std::string id;   // lower-case letters, digits, '_' and '-'
    std::string name; // a brand, not translated
    std::string home;
    std::string search; // the words follow, percent-encoded
    bool        builtin{false};

    // OAuth2 with an authorization code, for a client the person registers with the site.
    std::string oauth_authorize_url, oauth_token_url, oauth_scope;
    // An API key: as a bearer token, as the password of HTTP Basic beside a user name, or in a header of its own.
    KeyStyle    key_style{KeyStyle::None};
    std::string key_header;
    // A user name and password sent as HTTP Basic.
    bool password{false};
    // Answers 2xx to a request that carries a good token, key or password, and 401 or 403 to any other. With a
    // body the request is a POST of that JSON.
    std::string verify_url, verify_body;
    // The same for the session of the site's own pages: asked from a page of `home` with its cookies.
    std::string session_url, session_body;
    // The page the person signs in on for that session, with a password or another account the site takes.
    // Empty: `home`. A site whose sign-in page has no address of its own is reached from `home` by the button
    // or link with the text `login_button`, which the app presses for the person.
    std::string login_url, login_button;
    // Hosts the site serves model files from, beside the host of `home`.
    std::vector<std::string> file_hosts;

    // What the site can do, best first. Anonymous is always last.
    std::vector<LoginMethod> methods() const;
    // The name of one of the site's secrets: client_id, client_secret, token, refresh_token, api_key, username, password.
    std::string secret(const char* field) const { return "models." + id + "." + field; }

    // An error in a site a person typed, or empty. It is in English and marked for translation: show it through _L(). `others` are the sites there already.
    std::string    problem(const std::vector<ModelSite>& others) const;
    nlohmann::json to_json() const;
    static std::optional<ModelSite> from_json(const nlohmann::json& json);
};

// The sites the app knows without being told.
const std::vector<ModelSite>& builtin_model_sites();

// The built-in sites followed by the ones the person added, which are kept in a file of the configuration folder.
class ModelSiteList
{
public:
    explicit ModelSiteList(std::string file);
    const std::vector<ModelSite>& sites() const { return m_sites; }
    const ModelSite*              find(const std::string& id) const;
    // False, with nothing changed, when the site has a problem() or the file can't be written.
    bool add(ModelSite site);
    // Replaces a site the person added, found by its id, under the same conditions.
    bool update(ModelSite site);
    // Built-in sites stay.
    bool remove(const std::string& id);

private:
    bool save(const std::vector<ModelSite>& sites) const;

    std::string            m_file;
    std::vector<ModelSite> m_sites;
};

// The method to sign in with: the first the site can do whose secrets are there. Session needs none.
LoginMethod plan_login(const ModelSite& site, const std::function<bool(const std::string& secret)>& has_secret);

// What an attempt to sign in came to.
enum class LoginOutcome {
    SignedIn,
    Refused,     // the site answered that the token, key, password or session is not good: trying again can't help
    Unreachable, // no answer, or one that says to come back later
};
// `status` is the HTTP status, 0 when there was no answer.
LoginOutcome classify_login_answer(unsigned status);

// How often a site that can't be reached is tried, and how long to wait in between.
struct LoginRetry
{
    int attempts{3};         // in all
    int first_wait_ms{2000}; // doubled after each attempt
    int answer_within_s{15}; // an attempt with no answer by then counts as unreachable

    // The wait before the next attempt after `made` of them, none when that was the last.
    std::optional<int> wait_ms(int made) const;
};

}} // namespace Slic3r::GUI
