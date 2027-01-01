#pragma once

#include "ModelSites.hpp"

#include "slic3r/Utils/Http.hpp"

#include <wx/event.h>
#include <wx/string.h>
#include <wx/timer.h>
#include <wx/weakref.h>

#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <string>

class wxWebView;
class wxWebViewEvent;

namespace Slic3r { namespace GUI {

class HttpServer;

// Where the app stands with a site's account.
struct SiteLogin
{
    enum class State {
        Pending,   // being signed in
        SignedIn,
        Failed,    // refused, or no answer after every try
        Anonymous, // no account to sign in with
    };
    LoginMethod method{LoginMethod::Anonymous};
    State       state{State::Anonymous};
    wxString    detail; // one sentence for the person
};

// The browser the sites are told they are shown in, in the Models tab and when a session is checked.
const char* model_site_browser_agent();

// Sent to the ModelSiteLogins itself whenever a site's SiteLogin, or the list of sites, changes.
wxDECLARE_EVENT(EVT_MODEL_SITE_LOGINS_CHANGED, wxCommandEvent);

// Signs the app in to the model-sharing sites, each by the best method it has what it needs for.
//
// start() returns at once. Requests run on the HTTP client's threads and a session is checked in a web view that
// is never shown, so the UI thread only handles their answers. A site that can't be reached is tried again after
// a wait, a few times in all (LoginRetry); one that refuses is not. Nothing here asks the person anything, except
// authorize(), which they start themselves.
//
// UI thread only.
class ModelSiteLogins : public wxEvtHandler
{
public:
    ModelSiteLogins();
    ~ModelSiteLogins() override;

    // The app's own, made on first use. shut_down() ends it, before the app itself ends.
    static ModelSiteLogins& instance();
    static void             shut_down();
    // The same, or null when it was never made or is shut down: for a window that is being destroyed.
    static ModelSiteLogins* existing();

    const ModelSiteList& sites() const { return m_sites; }
    // SiteLogin of a site of sites().
    SiteLogin login(const std::string& id) const;

    // Signs in to every site. The secrets are read first, away from the UI thread.
    void start();
    // Signs in to one site again, from its first try.
    void sign_in(const std::string& id);

    // Adds or removes a site the person defined, with its secrets. False when it can't be done.
    bool add_site(const ModelSite& site);
    bool remove_site(const std::string& id);
    // Changes a site the person defined. It is signed in to as changed when the app next starts.
    bool update_site(const ModelSite& site);

    // OAuth2: opens the site's authorization page in the browser and waits for its answer on this computer, then
    // keeps the token and signs in. Needs the site's client_id secret. False when it can't start.
    bool authorize(const std::string& id);
    // The address a client registered with a site must name as its redirect address.
    static std::string oauth_redirect_address();

private:
    struct Entry
    {
        SiteLogin  login;
        int        run{0};  // raised whenever the site is started over, so that older answers are dropped
        int        made{0}; // tries of this run
        bool       refreshed{false};
        Http::Ptr  request;
        wxTimer    wait;
    };

    void  set(const std::string& id, SiteLogin::State state, const wxString& detail = wxString());
    void  changed();
    void  attempt(const std::string& id);
    void  ask(const std::string& id, LoginMethod method);
    // An attempt's answer: the HTTP status, 0 for none.
    void  answered(const std::string& id, int run, unsigned status);
    bool  refresh_token(const std::string& id);
    Entry& entry(const std::string& id);

    // The session of the site's own pages, asked in a web view that is not shown. One site at a time.
    void check_next_session();
    void on_probe_loaded(wxWebViewEvent& event);
    void on_probe_message(wxWebViewEvent& event);
    void probe_answered(unsigned status);

    void finish_authorization(const std::string& id, const std::string& error);

    ModelSiteList                                  m_sites;
    std::map<std::string, std::unique_ptr<Entry>>  m_entries;
    LoginRetry                                     m_retry;
    std::shared_ptr<std::atomic<bool>>             m_alive{std::make_shared<std::atomic<bool>>(true)};

    wxWeakRef<wxWebView>    m_probe;
    std::deque<std::string> m_session_queue;
    std::string             m_probing; // the site being asked, empty when none
    int                     m_probe_serial{0};
    bool                    m_probe_asked{false};
    wxTimer                 m_probe_wait;

    std::unique_ptr<HttpServer> m_oauth_server;
    std::string                 m_oauth_site;
    wxTimer                     m_oauth_wait;
};

}} // namespace Slic3r::GUI
