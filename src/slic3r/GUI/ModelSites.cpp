#include "ModelSites.hpp"

#include "I18N.hpp"

#include "libslic3r/Utils.hpp"

#include <boost/algorithm/string/predicate.hpp>
#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <sstream>
#include <system_error>
#include <utility>

namespace Slic3r { namespace GUI {

namespace {

bool is_https(const std::string& url) { return boost::starts_with(url, "https://") && url.size() > 8 && url.find_first_of(" \t\r\n\"<>") == std::string::npos; }

const char* key_style_id(ModelSite::KeyStyle style)
{
    switch (style) {
    case ModelSite::KeyStyle::Bearer: return "bearer";
    case ModelSite::KeyStyle::Basic: return "basic";
    case ModelSite::KeyStyle::Header: return "header";
    case ModelSite::KeyStyle::None: break;
    }
    return "";
}

std::vector<ModelSite> make_builtin_sites()
{
    std::vector<ModelSite> sites;
    {
        // No API for other programs: the person signs in on its pages.
        ModelSite site;
        site.id           = "printables";
        site.name         = "Printables";
        site.home         = "https://www.printables.com/model";
        site.search       = "https://www.printables.com/search/models?q=";
        site.session_url  = "https://api.printables.com/graphql/";
        site.session_body = R"({"query":"{ me { id } }"})";
        site.login_button = "Login";
        sites.push_back(std::move(site));
    }
    {
        ModelSite site;
        site.id          = "makerworld";
        site.name        = "MakerWorld";
        site.home        = "https://makerworld.com/en";
        site.search      = "https://makerworld.com/en/search/models?keyword=";
        site.session_url = "https://makerworld.com/api/v1/design-user-service/my/preference";
        site.file_hosts  = {"bblmw.com", "bambulab.com"};
        // The address of its sign-in page carries a ticket the home page makes.
        site.login_button = "Log In";
        sites.push_back(std::move(site));
    }
    {
        // An app registered at thingiverse.com/developers has a client id and secret for OAuth2, and an app token
        // that is used as a key.
        ModelSite site;
        site.id                  = "thingiverse";
        site.name                = "Thingiverse";
        site.home                = "https://www.thingiverse.com/";
        site.search              = "https://www.thingiverse.com/search?type=things&q=";
        site.oauth_authorize_url = "https://www.thingiverse.com/login/oauth/authorize";
        site.oauth_token_url     = "https://www.thingiverse.com/login/oauth/access_token";
        site.key_style           = ModelSite::KeyStyle::Bearer;
        site.verify_url          = "https://api.thingiverse.com/search/benchy?type=things&per_page=1";
        sites.push_back(std::move(site));
    }
    {
        // Nothing of Thangs answers whether its session is signed in, so it is searched without an account
        // unless the person signs in on its pages.
        ModelSite site;
        site.id     = "thangs";
        site.name   = "Thangs";
        site.home   = "https://thangs.com/";
        site.search = "https://thangs.com/search/";
        sites.push_back(std::move(site));
    }
    {
        // An API key from cults3d.com/en/api/keys, sent as the password of the account's nickname.
        ModelSite site;
        site.id          = "cults";
        site.name        = "Cults";
        site.home        = "https://cults3d.com/en";
        site.search      = "https://cults3d.com/en/search?q=";
        site.key_style   = ModelSite::KeyStyle::Basic;
        site.verify_url  = "https://cults3d.com/graphql";
        site.verify_body = R"({"query":"{ __typename }"})";
        sites.push_back(std::move(site));
    }
    for (ModelSite& site : sites)
        site.builtin = true;
    return sites;
}

} // namespace

const char* login_method_id(LoginMethod method)
{
    switch (method) {
    case LoginMethod::OAuth2: return "oauth2";
    case LoginMethod::ApiKey: return "api_key";
    case LoginMethod::Password: return "password";
    case LoginMethod::Session: return "session";
    case LoginMethod::Anonymous: break;
    }
    return "anonymous";
}

std::vector<LoginMethod> ModelSite::methods() const
{
    std::vector<LoginMethod> out;
    if (!oauth_authorize_url.empty() && !oauth_token_url.empty() && !verify_url.empty())
        out.push_back(LoginMethod::OAuth2);
    if (key_style != KeyStyle::None && !verify_url.empty())
        out.push_back(LoginMethod::ApiKey);
    if (password && !verify_url.empty())
        out.push_back(LoginMethod::Password);
    if (!session_url.empty())
        out.push_back(LoginMethod::Session);
    out.push_back(LoginMethod::Anonymous);
    return out;
}

std::string ModelSite::problem(const std::vector<ModelSite>& others) const
{
    if (id.empty() || id.size() > 40 || !std::all_of(id.begin(), id.end(), [](unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        }))
        return L("The id takes lower-case letters, digits, _ and - only.");
    if (std::any_of(others.begin(), others.end(), [this](const ModelSite& other) { return other.id == id; }))
        return L("There is a site with this id already.");
    if (name.empty() || name.size() > 60)
        return L("The site needs a name.");
    if (!is_https(home) || !is_https(search))
        return L("The home and search addresses must start with https://.");
    for (const std::string* url : {&oauth_authorize_url, &oauth_token_url, &verify_url, &session_url, &login_url})
        if (!url->empty() && !is_https(*url))
            return L("Every address must start with https://.");
    if (oauth_authorize_url.empty() != oauth_token_url.empty())
        return L("OAuth2 needs both the address to authorize at and the one that gives the token.");
    const bool by_request = !oauth_authorize_url.empty() || key_style != KeyStyle::None || password;
    if (by_request && verify_url.empty())
        return L("Signing in with a token, key or password needs an address to check it at.");
    if (key_style == KeyStyle::Header && key_header.empty())
        return L("A key sent in a header of its own needs the header's name.");
    for (const std::string* body : {&verify_body, &session_body})
        if (!body->empty() && nlohmann::json::parse(*body, nullptr, false).is_discarded())
            return L("A request body must be JSON.");
    return {};
}

nlohmann::json ModelSite::to_json() const
{
    nlohmann::json json{{"id", id}, {"name", name}, {"home", home}, {"search", search}};
    const auto put = [&json](const char* key, const std::string& value) {
        if (!value.empty())
            json[key] = value;
    };
    put("oauth_authorize_url", oauth_authorize_url);
    put("oauth_token_url", oauth_token_url);
    put("oauth_scope", oauth_scope);
    put("key_style", key_style_id(key_style));
    put("key_header", key_header);
    put("verify_url", verify_url);
    put("verify_body", verify_body);
    put("session_url", session_url);
    put("session_body", session_body);
    put("login_url", login_url);
    put("login_button", login_button);
    if (password)
        json["password"] = true;
    if (!file_hosts.empty())
        json["file_hosts"] = file_hosts;
    return json;
}

std::optional<ModelSite> ModelSite::from_json(const nlohmann::json& json)
{
    if (!json.is_object())
        return std::nullopt;
    const auto text = [&json](const char* key) {
        const auto found = json.find(key);
        return found != json.end() && found->is_string() ? found->get<std::string>() : std::string();
    };
    ModelSite site;
    site.id                  = text("id");
    site.name                = text("name");
    site.home                = text("home");
    site.search              = text("search");
    site.oauth_authorize_url = text("oauth_authorize_url");
    site.oauth_token_url     = text("oauth_token_url");
    site.oauth_scope         = text("oauth_scope");
    site.key_header          = text("key_header");
    site.verify_url          = text("verify_url");
    site.verify_body         = text("verify_body");
    site.session_url         = text("session_url");
    site.session_body        = text("session_body");
    site.login_url           = text("login_url");
    site.login_button        = text("login_button");
    const std::string style  = text("key_style");
    site.key_style = style == "bearer" ? KeyStyle::Bearer : style == "basic" ? KeyStyle::Basic : style == "header" ? KeyStyle::Header : KeyStyle::None;
    site.password  = json.value("password", nlohmann::json(false)) == true;
    if (const auto hosts = json.find("file_hosts"); hosts != json.end() && hosts->is_array())
        for (const nlohmann::json& host : *hosts)
            if (host.is_string())
                site.file_hosts.push_back(host.get<std::string>());
    return site;
}

const std::vector<ModelSite>& builtin_model_sites()
{
    static const std::vector<ModelSite> sites = make_builtin_sites();
    return sites;
}

ModelSiteList::ModelSiteList(std::string file) : m_file(std::move(file)), m_sites(builtin_model_sites())
{
    boost::nowide::ifstream in(m_file);
    if (!in)
        return;
    std::stringstream text;
    text << in.rdbuf();
    const nlohmann::json json = nlohmann::json::parse(text.str(), nullptr, false);
    if (!json.is_object() || !json.contains("sites") || !json["sites"].is_array()) {
        BOOST_LOG_TRIVIAL(warning) << "Model sites: " << m_file << " is not a list of sites and was not read.";
        return;
    }
    for (const nlohmann::json& entry : json["sites"]) {
        const std::optional<ModelSite> site = ModelSite::from_json(entry);
        if (site && site->problem(m_sites).empty())
            m_sites.push_back(*site);
        else
            BOOST_LOG_TRIVIAL(warning) << "Model sites: a site in " << m_file << " was left out"
                                       << (site ? ": " + site->problem(m_sites) : std::string("."));
    }
}

const ModelSite* ModelSiteList::find(const std::string& id) const
{
    const auto found = std::find_if(m_sites.begin(), m_sites.end(), [&id](const ModelSite& site) { return site.id == id; });
    return found == m_sites.end() ? nullptr : &*found;
}

bool ModelSiteList::add(ModelSite site)
{
    site.builtin = false;
    if (!site.problem(m_sites).empty())
        return false;
    std::vector<ModelSite> sites = m_sites;
    sites.push_back(std::move(site));
    if (!save(sites))
        return false;
    m_sites = std::move(sites);
    return true;
}

bool ModelSiteList::update(ModelSite site)
{
    site.builtin = false;
    std::vector<ModelSite> sites = m_sites;
    const auto found = std::find_if(sites.begin(), sites.end(), [&site](const ModelSite& old) { return !old.builtin && old.id == site.id; });
    if (found == sites.end())
        return false;
    std::vector<ModelSite> others = sites;
    others.erase(others.begin() + (found - sites.begin()));
    if (!site.problem(others).empty())
        return false;
    *found = std::move(site);
    if (!save(sites))
        return false;
    m_sites = std::move(sites);
    return true;
}

bool ModelSiteList::remove(const std::string& id)
{
    std::vector<ModelSite> sites = m_sites;
    const auto gone = std::remove_if(sites.begin(), sites.end(), [&id](const ModelSite& site) { return !site.builtin && site.id == id; });
    if (gone == sites.end())
        return false;
    sites.erase(gone, sites.end());
    if (!save(sites))
        return false;
    m_sites = std::move(sites);
    return true;
}

bool ModelSiteList::save(const std::vector<ModelSite>& sites) const
{
    nlohmann::json added = nlohmann::json::array();
    for (const ModelSite& site : sites)
        if (!site.builtin)
            added.push_back(site.to_json());
    const std::error_code failed = write_file_atomically(m_file, nlohmann::json{{"sites", added}}.dump(1) + "\n");
    if (failed)
        BOOST_LOG_TRIVIAL(warning) << "Model sites: could not write " << m_file << ": " << failed.message();
    return !failed;
}

LoginMethod plan_login(const ModelSite& site, const std::function<bool(const std::string&)>& has_secret)
{
    for (const LoginMethod method : site.methods()) {
        switch (method) {
        case LoginMethod::OAuth2:
            if (has_secret(site.secret("token")))
                return method;
            break;
        case LoginMethod::ApiKey:
            if (has_secret(site.secret("api_key")) && (site.key_style != ModelSite::KeyStyle::Basic || has_secret(site.secret("username"))))
                return method;
            break;
        case LoginMethod::Password:
            if (has_secret(site.secret("username")) && has_secret(site.secret("password")))
                return method;
            break;
        case LoginMethod::Session:
        case LoginMethod::Anonymous: return method;
        }
    }
    return LoginMethod::Anonymous;
}

LoginOutcome classify_login_answer(unsigned status)
{
    if (status >= 200 && status < 300)
        return LoginOutcome::SignedIn;
    // No answer, a timeout, too many requests, or the server's own trouble.
    if (status == 0 || status == 408 || status == 425 || status == 429 || status >= 500)
        return LoginOutcome::Unreachable;
    return LoginOutcome::Refused;
}

std::optional<int> LoginRetry::wait_ms(int made) const
{
    if (made < 1 || made >= attempts)
        return std::nullopt;
    return first_wait_ms << std::min(made - 1, 10);
}

}} // namespace Slic3r::GUI
