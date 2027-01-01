#pragma once

#include <wx/longlong.h>
#include <wx/panel.h>
#include <wx/string.h>

#include <wx/timer.h>

#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

class wxBoxSizer;
class wxChoice;
class wxCommandEvent;
class wxSearchCtrl;
class wxWebView;
class wxWebViewEvent;
class wxWindow;

namespace Slic3r { namespace GUI {

// The Models tab: the model-sharing sites in a web view, with one search box for all of them. A site's own
// "open in slicer" link, or a direct link to a model file, opens in Prepare instead of leaving the app.
// Under the search box, a dot per site says how the app's own sign-in to it went (ModelSiteLogins).
// The sites are shown as they are; nothing is read from their pages. A model file is fetched by the page itself
// where that works, so the person's sign-in on the site is what allows it, and handed over in parts; otherwise,
// and for a file the page can't fetch, the app's own downloader gets it without that sign-in.
class ModelSitesPanel : public wxPanel
{
public:
    explicit ModelSitesPanel(wxWindow* parent);
    ~ModelSitesPanel() override;

    // The ids of the sites the app knows without being told, in the order the tab lists them. search() takes these
    // and the ids of the sites the person added.
    static std::vector<std::string> site_ids();

    // Shows the site's results for the words, or its front page without any. An unknown site is ignored.
    void search(const std::string& site, const wxString& words);

private:
    void search_selected();
    // Shows the page the site signs people in on, and asks the site after each page until the sign-in is there.
    void sign_in_on_site(const std::string& site);
    // Lists the sites of the app's ModelSiteLogins, which also has how the sign-in to each went.
    void fill_sites();
    void show_accounts();
    void on_logins_changed(wxCommandEvent& event);
    void on_navigating(wxWebViewEvent& event);
    void on_new_window(wxWebViewEvent& event);
    // True when the link is a model to open here, which it then does after asking about an unfamiliar host.
    bool take_model_link(const wxString& url);

    // A file on its way from the page.
    struct Transfer
    {
        std::string url;      // set for a fetch this panel asked for: what the app's downloader gets if the page fails
        std::string folder, part, name;
        std::string from;     // the host of the page that sent it
        std::FILE*  file{nullptr};
        uint64_t    size{0}, got{0};
        bool        begun{false};
    };
    void fetch_in_page(const std::string& url);
    void on_page_message(wxWebViewEvent& event);
    // Drops the transfer and what it wrote. With fall_back, a fetch this panel asked for goes to the downloader.
    void give_up(const std::string& id, bool fall_back);
    void finish(const std::string& id);

    std::map<std::string, Transfer> m_transfers;
    wxTimer                         m_waiting; // for a page that never answers
    int                             m_asked{0};

    std::vector<std::string> m_ids; // of the sites in m_site
    wxBoxSizer*              m_accounts{nullptr};
    wxLongLong               m_session_asked{0};
    bool                     m_signing_in{false};
    std::string              m_press; // the text of the sign-in button to press on the page that loads next

    wxChoice*     m_site{nullptr};
    wxSearchCtrl* m_words{nullptr};
    wxWebView*    m_browser{nullptr};
};

}} // namespace Slic3r::GUI
