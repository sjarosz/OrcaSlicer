#include "ModelSiteLogins.hpp"

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "HttpServer.hpp"
#include "I18N.hpp"
#include "MainFrame.hpp"
#include "Widgets/WebView.hpp"
#include "format.hpp"

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/Utils/SecretStore.hpp"

#include <boost/algorithm/string/predicate.hpp>
#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <nlohmann/json.hpp>

#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include <wx/uri.h>
#include <wx/utils.h>
#include <wx/webview.h>
#include <wx/window.h>

#include <algorithm>
#include <array>
#include <thread>
#include <utility>

namespace Slic3r { namespace GUI {

wxDEFINE_EVENT(EVT_MODEL_SITE_LOGINS_CHANGED, wxCommandEvent);

namespace {

// Not 13618, the cloud login's, nor 13619, the automation server's.
constexpr int         OAUTH_PORT       = 13647;
constexpr int         OAUTH_ANSWER_MS  = 5 * 60 * 1000;
constexpr const char* CONFIG_SECTION   = "model_sites";
constexpr std::array<const char*, 7> SECRET_FIELDS{"client_id", "client_secret", "token", "refresh_token", "api_key", "username", "password"};

std::string secret(const ModelSite& site, const char* field) { return SecretStore::instance().get(site.secret(field)).value_or(std::string()); }

std::string random_hex(size_t bytes)
{
    static const char*         digits = "0123456789abcdef";
    std::vector<unsigned char> raw(bytes);
    RAND_bytes(raw.data(), int(raw.size()));
    std::string out;
    for (const unsigned char c : raw) {
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    return out;
}

// The S256 challenge of a PKCE verifier: its SHA-256 in base64 for URLs, without padding.
std::string pkce_challenge(const std::string& verifier)
{
    unsigned char hash[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(verifier.data()), verifier.size(), hash);
    std::string text(4 * ((SHA256_DIGEST_LENGTH + 2) / 3) + 1, '\0');
    text.resize(size_t(EVP_EncodeBlock(reinterpret_cast<unsigned char*>(text.data()), hash, SHA256_DIGEST_LENGTH)));
    std::replace(text.begin(), text.end(), '+', '-');
    std::replace(text.begin(), text.end(), '/', '_');
    text.erase(std::find(text.begin(), text.end(), '='), text.end());
    return text;
}

std::string form(const std::vector<std::pair<std::string, std::string>>& fields)
{
    std::string out;
    for (const auto& [name, value] : fields)
        if (!value.empty())
            out += (out.empty() ? "" : "&") + name + "=" + Http::url_encode(value);
    return out;
}

// A field of a token endpoint's answer, which is JSON by the standard and a form with some sites.
std::string token_field(const std::string& body, const std::string& name)
{
    const nlohmann::json json = nlohmann::json::parse(body, nullptr, false);
    if (json.is_object()) {
        const auto found = json.find(name);
        return found != json.end() && found->is_string() ? found->get<std::string>() : std::string();
    }
    return Http::url_decode(url_get_param("?" + body, name));
}

// Asks a token endpoint on the calling thread. The answer's body, empty when there was none.
std::string ask_for_token(const std::string& url, const std::string& fields)
{
    std::string body;
    Http        http = Http::post(url);
    http.header("Content-Type", "application/x-www-form-urlencoded")
        .header("Accept", "application/json")
        .tls_verify(true)
        .timeout_connect(10)
        .timeout_max(20)
        .set_post_body(fields)
        .on_complete([&body](std::string answer, unsigned) { body = std::move(answer); })
        .on_error([](std::string, std::string error, unsigned status) {
            BOOST_LOG_TRIVIAL(warning) << "Model sites: the token request failed, status " << status << " " << error;
        })
        .perform_sync();
    return body;
}

std::string origin_of(const std::string& url)
{
    const wxURI uri(from_u8(url));
    return into_u8(uri.GetScheme() + "://" + uri.GetServer() + (uri.HasPort() ? ":" + uri.GetPort() : wxString()));
}

wxString signed_in_text(LoginMethod method)
{
    switch (method) {
    case LoginMethod::OAuth2: return _L("Signed in with OAuth2.");
    case LoginMethod::ApiKey: return _L("Signed in with an API key.");
    case LoginMethod::Password: return _L("Signed in with a user name and password.");
    case LoginMethod::Session: return _L("Signed in on the site's own pages.");
    case LoginMethod::Anonymous: break;
    }
    return wxString();
}

wxString refused_text(LoginMethod method)
{
    switch (method) {
    case LoginMethod::OAuth2: return _L("The site refused the token. Authorize the app again.");
    case LoginMethod::ApiKey: return _L("The site refused the API key.");
    case LoginMethod::Password: return _L("The site refused the user name or password.");
    case LoginMethod::Session: return _L("The sign-in on the site's own pages has ended. Sign in there again.");
    case LoginMethod::Anonymous: break;
    }
    return wxString();
}

} // namespace

const char* model_site_browser_agent()
{
    return "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/17.6 Safari/605.1.15";
}

namespace {
std::unique_ptr<ModelSiteLogins> g_logins;
}

ModelSiteLogins& ModelSiteLogins::instance()
{
    if (!g_logins)
        g_logins = std::make_unique<ModelSiteLogins>();
    return *g_logins;
}

void ModelSiteLogins::shut_down() { g_logins.reset(); }

ModelSiteLogins* ModelSiteLogins::existing() { return g_logins.get(); }

ModelSiteLogins::ModelSiteLogins() : m_sites((boost::filesystem::path(data_dir()) / "model_sites.json").string())
{
    for (const ModelSite& site : m_sites.sites())
        entry(site.id);
    m_probe_wait.Bind(wxEVT_TIMER, [this](wxTimerEvent&) { probe_answered(0); });
    m_oauth_wait.Bind(wxEVT_TIMER, [this](wxTimerEvent&) {
        if (!m_oauth_site.empty())
            set(std::exchange(m_oauth_site, std::string()), SiteLogin::State::Failed, _L("No answer came from the browser."));
        m_oauth_server.reset();
    });
}

ModelSiteLogins::~ModelSiteLogins()
{
    m_alive->store(false);
    for (const auto& [id, entry] : m_entries)
        if (entry->request)
            entry->request->cancel();
    if (m_probe)
        m_probe->Destroy();
}

ModelSiteLogins::Entry& ModelSiteLogins::entry(const std::string& id)
{
    std::unique_ptr<Entry>& found = m_entries[id];
    if (!found) {
        found = std::make_unique<Entry>();
        found->wait.Bind(wxEVT_TIMER, [this, id](wxTimerEvent&) { attempt(id); });
    }
    return *found;
}

SiteLogin ModelSiteLogins::login(const std::string& id) const
{
    const auto found = m_entries.find(id);
    return found == m_entries.end() ? SiteLogin() : found->second->login;
}

void ModelSiteLogins::changed()
{
    wxCommandEvent event(EVT_MODEL_SITE_LOGINS_CHANGED);
    event.SetEventObject(this);
    ProcessEvent(event);
}

void ModelSiteLogins::set(const std::string& id, SiteLogin::State state, const wxString& detail)
{
    SiteLogin& login = entry(id).login;
    login.state      = state;
    login.detail     = detail;
    if (state == SiteLogin::State::SignedIn || state == SiteLogin::State::Failed)
        BOOST_LOG_TRIVIAL(info) << "Model sites: " << id << (state == SiteLogin::State::SignedIn ? " signed in, " : " not signed in, ")
                                << login_method_id(login.method);
    changed();
}

void ModelSiteLogins::start()
{
    for (const ModelSite& site : m_sites.sites()) {
        SiteLogin& login = entry(site.id).login;
        login.state      = SiteLogin::State::Pending;
        login.detail     = _L("Signing in...");
    }
    changed();
    // The first read of a secret opens the file and the keychain, which may take its time.
    std::thread([this, alive = m_alive] {
        SecretStore::instance().has("models.ready");
        wxGetApp().CallAfter([this, alive] {
            if (!alive->load())
                return;
            const std::vector<ModelSite> sites = m_sites.sites();
            for (const ModelSite& site : sites)
                sign_in(site.id);
        });
    }).detach();
}

void ModelSiteLogins::sign_in(const std::string& id)
{
    if (m_sites.find(id) == nullptr)
        return;
    Entry& e = entry(id);
    ++e.run;
    e.made      = 0;
    e.refreshed = false;
    e.wait.Stop();
    if (e.request)
        std::exchange(e.request, nullptr)->cancel();
    attempt(id);
}

void ModelSiteLogins::attempt(const std::string& id)
{
    const ModelSite* site = m_sites.find(id);
    if (site == nullptr)
        return;
    Entry&            e      = entry(id);
    const LoginMethod method = plan_login(*site, [](const std::string& name) { return SecretStore::instance().has(name); });
    e.login.method           = method;
    if (method == LoginMethod::Anonymous) {
        set(id, SiteLogin::State::Anonymous,
            site->methods().size() > 1 ? _L("No account is set for this site.") : _L("This site is searched without an account."));
        return;
    }
    set(id, SiteLogin::State::Pending, e.made == 0 ? _L("Signing in...") : _L("No answer yet. Trying again..."));
    if (method == LoginMethod::Session) {
        if (std::find(m_session_queue.begin(), m_session_queue.end(), id) == m_session_queue.end())
            m_session_queue.push_back(id);
        check_next_session();
    } else
        ask(id, method);
}

void ModelSiteLogins::ask(const std::string& id, LoginMethod method)
{
    const ModelSite& site = *m_sites.find(id);
    Entry&           e    = entry(id);
    ++e.made;
    Http http = site.verify_body.empty() ? Http::get(site.verify_url) : Http::post(site.verify_url);
    if (!site.verify_body.empty())
        http.header("Content-Type", "application/json").set_post_body(site.verify_body);
    http.header("Accept", "application/json").tls_verify(true).timeout_connect(10).timeout_max(m_retry.answer_within_s);
    if (method == LoginMethod::OAuth2)
        http.header("Authorization", "Bearer " + secret(site, "token"));
    else if (method == LoginMethod::Password)
        http.auth_basic(secret(site, "username"), secret(site, "password"));
    else if (site.key_style == ModelSite::KeyStyle::Bearer)
        http.header("Authorization", "Bearer " + secret(site, "api_key"));
    else if (site.key_style == ModelSite::KeyStyle::Basic)
        http.auth_basic(secret(site, "username"), secret(site, "api_key"));
    else
        http.header(site.key_header, secret(site, "api_key"));
    // Called on the request's thread.
    const auto done = [this, alive = m_alive, id, run = e.run](unsigned status) {
        wxGetApp().CallAfter([this, alive, id, run, status] {
            if (alive->load())
                answered(id, run, status);
        });
    };
    http.on_complete([done](std::string, unsigned status) { done(status); });
    http.on_error([done](std::string, std::string, unsigned status) { done(status); });
    e.request = http.perform();
}

void ModelSiteLogins::answered(const std::string& id, int run, unsigned status)
{
    const ModelSite* site = m_sites.find(id);
    Entry&           e    = entry(id);
    if (site == nullptr || run != e.run)
        return;
    e.request.reset();
    const LoginMethod method     = e.login.method;
    BOOST_LOG_TRIVIAL(info) << "Model sites: " << id << " answered " << status << " to try " << e.made << ", " << login_method_id(method);
    AppConfig&        config     = *wxGetApp().app_config;
    const bool        was_inside = method == LoginMethod::Session && config.get_bool(CONFIG_SECTION, id);
    switch (classify_login_answer(status)) {
    case LoginOutcome::SignedIn:
        if (method == LoginMethod::Session)
            config.set(CONFIG_SECTION, id, true);
        set(id, SiteLogin::State::SignedIn, signed_in_text(method));
        break;
    case LoginOutcome::Refused:
        if (method == LoginMethod::OAuth2 && !e.refreshed && refresh_token(id))
            break;
        // A session that was never signed in is no failure: the site is then searched without an account.
        if (method == LoginMethod::Session && !was_inside) {
            set(id, SiteLogin::State::Anonymous, _L("Not signed in on the site's own pages. Sign in there to use your account."));
            break;
        }
        if (method == LoginMethod::Session)
            config.set(CONFIG_SECTION, id, false);
        set(id, SiteLogin::State::Failed, refused_text(method));
        break;
    case LoginOutcome::Unreachable:
        if (const std::optional<int> wait = m_retry.wait_ms(e.made)) {
            e.wait.StartOnce(*wait);
            set(id, SiteLogin::State::Pending, _L("No answer yet. Trying again..."));
        } else
            set(id, SiteLogin::State::Failed,
                format_wxstr(_L_PLURAL("The site did not answer after %1% try.", "The site did not answer after %1% tries.", e.made), e.made));
        break;
    }
}

bool ModelSiteLogins::refresh_token(const std::string& id)
{
    const ModelSite&  site    = *m_sites.find(id);
    Entry&            e       = entry(id);
    const std::string refresh = secret(site, "refresh_token");
    if (refresh.empty())
        return false;
    e.refreshed = true;
    const std::string fields = form({{"grant_type", "refresh_token"},
                                     {"refresh_token", refresh},
                                     {"client_id", secret(site, "client_id")},
                                     {"client_secret", secret(site, "client_secret")}});
    std::thread([this, alive = m_alive, id, run = e.run, url = site.oauth_token_url, fields, token = site.secret("token"),
                 kept = site.secret("refresh_token")] {
        const std::string body  = ask_for_token(url, fields);
        const std::string fresh = token_field(body, "access_token");
        if (!fresh.empty()) {
            SecretStore::instance().set(token, fresh);
            if (const std::string next = token_field(body, "refresh_token"); !next.empty())
                SecretStore::instance().set(kept, next);
        }
        wxGetApp().CallAfter([this, alive, id, run, renewed = !fresh.empty()] {
            if (!alive->load() || run != entry(id).run || m_sites.find(id) == nullptr)
                return;
            if (renewed)
                ask(id, LoginMethod::OAuth2);
            else
                set(id, SiteLogin::State::Failed, refused_text(LoginMethod::OAuth2));
        });
    }).detach();
    return true;
}

// ---- The session of the site's own pages

void ModelSiteLogins::check_next_session()
{
    if (!m_probing.empty() || m_session_queue.empty())
        return;
    m_probing = m_session_queue.front();
    m_session_queue.pop_front();
    const ModelSite* site = m_sites.find(m_probing);
    if (site == nullptr) {
        m_probing.clear();
        check_next_session();
        return;
    }
    ++entry(m_probing).made;
    ++m_probe_serial;
    m_probe_asked = false;
    m_probe_wait.StartOnce(m_retry.answer_within_s * 1000);
    if (!m_probe) {
        wxWindow* parent = wxGetApp().mainframe;
        wxWebView* view  = parent != nullptr ? WebView::CreateWebView(parent, wxEmptyString) : nullptr;
        if (view == nullptr) {
            probe_answered(0);
            return;
        }
        // Never shown: it only has the cookies the Models tab's pages have.
        view->Hide();
        view->SetSize(0, 0, 1, 1);
        view->SetUserAgent(model_site_browser_agent());
        // Asked as soon as the site's page is there, without waiting for all of it.
        view->Bind(wxEVT_WEBVIEW_NAVIGATED, &ModelSiteLogins::on_probe_loaded, this);
        view->Bind(wxEVT_WEBVIEW_LOADED, &ModelSiteLogins::on_probe_loaded, this);
        view->Bind(wxEVT_WEBVIEW_ERROR, &ModelSiteLogins::on_probe_loaded, this);
        view->Bind(wxEVT_WEBVIEW_SCRIPT_MESSAGE_RECEIVED, &ModelSiteLogins::on_probe_message, this);
        m_probe = view;
    }
    // The site's own page, so that the request comes from the site itself as the Models tab's would.
    m_probe->LoadURL(from_u8(site->home));
}

void ModelSiteLogins::on_probe_loaded(wxWebViewEvent& event)
{
    event.Skip();
    const ModelSite* site = m_sites.find(m_probing);
    if (site == nullptr || m_probe_asked || !m_probe || !boost::starts_with(into_u8(event.GetURL()), origin_of(site->home)))
        return;
    m_probe_asked = true;
    const nlohmann::json url = site->session_url, body = site->session_body;
    const std::string    script =
        "(function(){var post=function(s){var m=JSON.stringify({orca_login:" + std::to_string(m_probe_serial) +
        ",status:s});try{(window.webkit&&window.webkit.messageHandlers&&window.webkit.messageHandlers.wx||"
        "window.chrome&&window.chrome.webview||window.wx).postMessage(m);}catch(e){}};var body=" + body.dump() +
        ";fetch(" + url.dump() +
        ",body?{method:'POST',credentials:'include',headers:{'Content-Type':'application/json'},body:body}:{credentials:'include'})"
        ".then(function(r){post(r.status);},function(){post(0);});})();";
    m_probe->RunScriptAsync(from_u8(script));
}

void ModelSiteLogins::on_probe_message(wxWebViewEvent& event)
{
    const nlohmann::json message = nlohmann::json::parse(into_u8(event.GetString()), nullptr, false);
    if (!message.is_object() || !message.value("orca_login", nlohmann::json()).is_number_integer() ||
        !message.value("status", nlohmann::json()).is_number_unsigned())
        return;
    // Outside the web view's own callback.
    wxGetApp().CallAfter([this, alive = m_alive, serial = message["orca_login"].get<int>(), status = message["status"].get<unsigned>()] {
        if (alive->load() && serial == m_probe_serial && !m_probing.empty())
            probe_answered(status);
    });
}

void ModelSiteLogins::probe_answered(unsigned status)
{
    m_probe_wait.Stop();
    ++m_probe_serial;
    if (m_probe) {
        m_probe->Stop();
        if (m_session_queue.empty())
            m_probe->LoadURL("about:blank");
    }
    const std::string id = std::exchange(m_probing, std::string());
    if (!id.empty())
        answered(id, entry(id).run, status);
    check_next_session();
}

// ---- Sites the person defined

bool ModelSiteLogins::add_site(const ModelSite& site)
{
    if (!m_sites.add(site))
        return false;
    sign_in(site.id);
    return true;
}

bool ModelSiteLogins::update_site(const ModelSite& site)
{
    if (!m_sites.update(site))
        return false;
    changed();
    return true;
}

bool ModelSiteLogins::remove_site(const std::string& id)
{
    const ModelSite* site = m_sites.find(id);
    if (site == nullptr || site->builtin)
        return false;
    const ModelSite gone = *site;
    if (!m_sites.remove(id))
        return false;
    for (const char* field : SECRET_FIELDS)
        SecretStore::instance().erase(gone.secret(field));
    m_session_queue.erase(std::remove(m_session_queue.begin(), m_session_queue.end(), id), m_session_queue.end());
    if (const auto found = m_entries.find(id); found != m_entries.end()) {
        if (found->second->request)
            found->second->request->cancel();
        m_entries.erase(found);
    }
    changed();
    return true;
}

// ---- OAuth2

std::string ModelSiteLogins::oauth_redirect_address() { return "http://localhost:" + std::to_string(OAUTH_PORT) + "/callback"; }

bool ModelSiteLogins::authorize(const std::string& id)
{
    const ModelSite* site = m_sites.find(id);
    if (site == nullptr || site->oauth_authorize_url.empty() || secret(*site, "client_id").empty())
        return false;
    m_oauth_wait.Stop();
    m_oauth_server.reset();
    if (!m_oauth_site.empty())
        sign_in(std::exchange(m_oauth_site, std::string()));

    const std::string state = random_hex(16), verifier = random_hex(32), redirect = oauth_redirect_address();
    const std::string exchange = form({{"grant_type", "authorization_code"},
                                       {"client_id", secret(*site, "client_id")},
                                       {"client_secret", secret(*site, "client_secret")},
                                       {"redirect_uri", redirect},
                                       {"code_verifier", verifier}});
    const std::string done_page = "<html><body><h3>" + into_u8(_L("OrcaSlicer is signed in. You can close this page.")) + "</h3></body></html>";
    const std::string fail_page = "<html><body><h3>" + into_u8(_L("OrcaSlicer could not be signed in. Close this page and try again.")) +
                                  "</h3></body></html>";
    m_oauth_server = std::make_unique<HttpServer>(OAUTH_PORT);
    // Called on the server's thread.
    m_oauth_server->set_request_handler(
        [this, alive = m_alive, id, state, exchange, done_page, fail_page, url = site->oauth_token_url, token = site->secret("token"),
         kept = site->secret("refresh_token")](const std::string& request) -> std::shared_ptr<HttpServer::Response> {
            if (!boost::contains(request, "/callback"))
                return std::make_shared<HttpServer::ResponseNotFound>();
            const std::string code = Http::url_decode(url_get_param(request, "code"));
            std::string       error;
            if (url_get_param(request, "state") != state)
                error = "the answer is not for this request";
            else if (code.empty())
                error = "the site gave no code";
            else {
                const std::string body  = ask_for_token(url, exchange + "&code=" + Http::url_encode(code));
                const std::string fresh = token_field(body, "access_token");
                if (fresh.empty())
                    error = "the site gave no token";
                else {
                    SecretStore::instance().set(token, fresh);
                    SecretStore::instance().set(kept, token_field(body, "refresh_token"));
                }
            }
            wxGetApp().CallAfter([this, alive, id, error] {
                if (alive->load())
                    finish_authorization(id, error);
            });
            return std::make_shared<HttpServer::ResponseHtml>(error.empty() ? done_page : fail_page);
        });
    try {
        m_oauth_server->start();
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(warning) << "Model sites: could not listen for the browser's answer: " << e.what();
        m_oauth_server.reset();
        return false;
    }
    const std::string url = site->oauth_authorize_url + (site->oauth_authorize_url.find('?') == std::string::npos ? "?" : "&") +
                            form({{"response_type", "code"},
                                  {"client_id", secret(*site, "client_id")},
                                  {"redirect_uri", redirect},
                                  {"scope", site->oauth_scope},
                                  {"state", state},
                                  {"code_challenge", pkce_challenge(verifier)},
                                  {"code_challenge_method", "S256"}});
    m_oauth_site = id;
    ++entry(id).run; // drops the answer of a check under way
    entry(id).login.method = LoginMethod::OAuth2;
    set(id, SiteLogin::State::Pending, _L("Waiting for you to authorize the app in your web browser..."));
    m_oauth_wait.StartOnce(OAUTH_ANSWER_MS);
    wxLaunchDefaultBrowser(from_u8(url));
    return true;
}

void ModelSiteLogins::finish_authorization(const std::string& id, const std::string& error)
{
    if (id != m_oauth_site)
        return;
    m_oauth_site.clear();
    // The server goes a little later, once the page above has reached the browser.
    m_oauth_wait.StartOnce(3000);
    if (error.empty())
        sign_in(id);
    else {
        BOOST_LOG_TRIVIAL(warning) << "Model sites: " << id << " was not authorized: " << error;
        set(id, SiteLogin::State::Failed, _L("The site did not authorize the app."));
    }
}

}} // namespace Slic3r::GUI
