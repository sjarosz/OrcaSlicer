#pragma once

#include <wx/panel.h>
#include <wx/string.h>

#include <string>
#include <vector>

class wxChoice;
class wxSearchCtrl;
class wxWebView;
class wxWebViewEvent;
class wxWindow;

namespace Slic3r { namespace GUI {

// The Models tab: the model-sharing sites in a web view, with one search box for all of them. A site's own
// "open in slicer" link, or a direct link to a model file, opens in Prepare instead of leaving the app.
// The sites are shown as they are; nothing is read from their pages.
class ModelSitesPanel : public wxPanel
{
public:
    explicit ModelSitesPanel(wxWindow* parent);

    // The ids search() takes, in the order the tab lists them.
    static std::vector<std::string> site_ids();

    // Shows the site's results for the words, or its front page without any. An unknown site is ignored.
    void search(const std::string& site, const wxString& words);

private:
    void search_selected();
    void on_navigating(wxWebViewEvent& event);
    void on_new_window(wxWebViewEvent& event);
    // True when the link is a model to open here, which it then does after asking about an unfamiliar host.
    bool take_model_link(const wxString& url);

    wxChoice*     m_site{nullptr};
    wxSearchCtrl* m_words{nullptr};
    wxWebView*    m_browser{nullptr};
};

}} // namespace Slic3r::GUI
