#include "ModelSitesPanel.hpp"

#include "DownloaderFileGet.hpp"
#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MsgDialog.hpp"
#include "Widgets/WebView.hpp"
#include "format.hpp"

#include <boost/log/trivial.hpp>

#include <wx/button.h>
#include <wx/choice.h>
#include <wx/defs.h>
#include <wx/event.h>
#include <wx/sizer.h>
#include <wx/srchctrl.h>
#include <wx/uri.h>
#include <wx/webview.h>

#include <algorithm>
#include <array>

namespace Slic3r { namespace GUI {

namespace {

struct Site
{
    const char* id;
    const char* name;   // a brand, not translated
    const char* home;
    const char* search; // the words follow, percent-encoded
};

constexpr std::array<Site, 5> SITES{{
    {"printables", "Printables", "https://www.printables.com/model", "https://www.printables.com/search/models?q="},
    {"makerworld", "MakerWorld", "https://makerworld.com/en", "https://makerworld.com/en/search/models?keyword="},
    {"thingiverse", "Thingiverse", "https://www.thingiverse.com/", "https://www.thingiverse.com/search?type=things&q="},
    {"thangs", "Thangs", "https://thangs.com/", "https://thangs.com/search/"},
    {"cults", "Cults", "https://cults3d.com/en", "https://cults3d.com/en/search?q="},
}};

// Hosts the sites above serve their files from. A file on any other host is opened only after a question.
constexpr std::array<const char*, 7> FILE_HOSTS{"printables.com", "makerworld.com", "bblmw.com", "thingiverse.com",
                                                "thangs.com",     "cults3d.com",    "bambulab.com"};

std::string percent_encoded(const wxString& words)
{
    static const char* hex = "0123456789ABCDEF";
    std::string        out;
    for (const unsigned char c : into_u8(words)) {
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-' || c == '_' || c == '.' || c == '~')
            out += char(c);
        else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

bool is_slicer_scheme(const wxString& scheme)
{
    return scheme == "orcaslicer" || scheme == "prusaslicer" || scheme == "bambustudio" || scheme == "bambustudioopen" || scheme == "cura";
}

bool is_model_file(const wxString& path)
{
    const wxString name = path.Lower();
    for (const char* ending : {".stl", ".3mf", ".step", ".stp", ".obj"})
        if (name.EndsWith(ending))
            return true;
    return false;
}

} // namespace

ModelSitesPanel::ModelSitesPanel(wxWindow* parent) : wxPanel(parent)
{
    auto* bar = new wxBoxSizer(wxHORIZONTAL);
    auto* back = new wxButton(this, wxID_ANY, _L_CONTEXT("Back", "Navigation"));
    m_site = new wxChoice(this, wxID_ANY);
    for (const Site& site : SITES)
        m_site->Append(site.name);
    m_site->SetSelection(0);
    m_words = new wxSearchCtrl(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxTE_PROCESS_ENTER);
    m_words->SetDescriptiveText(_L("Search for models"));
    auto* go = new wxButton(this, wxID_ANY, _L("Search"));
    const int gap = FromDIP(8);
    bar->Add(back, 0, wxALL | wxALIGN_CENTER_VERTICAL, gap);
    bar->Add(m_site, 0, wxTOP | wxBOTTOM | wxRIGHT | wxALIGN_CENTER_VERTICAL, gap);
    bar->Add(m_words, 1, wxTOP | wxBOTTOM | wxRIGHT | wxALIGN_CENTER_VERTICAL, gap);
    bar->Add(go, 0, wxTOP | wxBOTTOM | wxRIGHT | wxALIGN_CENTER_VERTICAL, gap);

    m_browser = WebView::CreateWebView(this, SITES.front().home);
    auto* sizer = new wxBoxSizer(wxVERTICAL);
    sizer->Add(bar, 0, wxEXPAND);
    sizer->Add(m_browser, 1, wxEXPAND);
    SetSizer(sizer);

    back->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (m_browser->CanGoBack())
            m_browser->GoBack();
    });
    go->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { search_selected(); });
    m_site->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { search_selected(); });
    m_words->Bind(wxEVT_TEXT_ENTER, [this](wxCommandEvent&) { search_selected(); });
    m_words->Bind(wxEVT_SEARCHCTRL_SEARCH_BTN, [this](wxCommandEvent&) { search_selected(); });
    m_browser->Bind(wxEVT_WEBVIEW_NAVIGATING, &ModelSitesPanel::on_navigating, this);
    m_browser->Bind(wxEVT_WEBVIEW_NEWWINDOW, &ModelSitesPanel::on_new_window, this);
}

std::vector<std::string> ModelSitesPanel::site_ids()
{
    std::vector<std::string> ids;
    for (const Site& site : SITES)
        ids.emplace_back(site.id);
    return ids;
}

void ModelSitesPanel::search(const std::string& site, const wxString& words)
{
    const auto found = std::find_if(SITES.begin(), SITES.end(), [&site](const Site& s) { return site == s.id; });
    if (found == SITES.end())
        return;
    m_site->SetSelection(int(found - SITES.begin()));
    m_words->ChangeValue(words);
    search_selected();
}

void ModelSitesPanel::search_selected()
{
    const Site&    site  = SITES[std::max(0, m_site->GetSelection())];
    const wxString words = m_words->GetValue().Trim().Trim(false);
    m_browser->LoadURL(words.empty() ? wxString(site.home) : from_u8(site.search + percent_encoded(words)));
}

void ModelSitesPanel::on_navigating(wxWebViewEvent& event)
{
    const wxString url    = event.GetURL();
    const wxString scheme = wxURI(url).GetScheme().Lower();
    if (take_model_link(url))
        event.Veto();
    // A page may frame about: and blob: content; anything else than the web has no business here.
    else if (scheme != "https" && scheme != "http" && scheme != "about" && scheme != "blob" && scheme != "data")
        event.Veto();
    else
        event.Skip();
}

void ModelSitesPanel::on_new_window(wxWebViewEvent& event)
{
    const wxString url = event.GetURL();
    event.Veto();
    if (take_model_link(url))
        return;
    const wxString scheme = wxURI(url).GetScheme().Lower();
    if (scheme == "https" || scheme == "http")
        m_browser->LoadURL(url);
}

bool ModelSitesPanel::take_model_link(const wxString& url)
{
    const wxURI    uri(url);
    const wxString scheme = uri.GetScheme().Lower();
    wxString       file;
    if (is_slicer_scheme(scheme)) {
        // The file is percent-encoded: behind the scheme in bambustudioopen://, behind file= in the others.
        const wxString rest = url.AfterFirst(':').Mid(2);
        const int      at   = rest.Find("file=");
        file = wxURI::Unescape(scheme == "bambustudioopen" ? rest : at != wxNOT_FOUND ? rest.Mid(at + 5) : wxString());
        BOOST_LOG_TRIVIAL(info) << "Model link from a site, scheme " << into_u8(scheme) << ", host " << into_u8(wxURI(file).GetServer());
    } else if (scheme == "https" && is_model_file(uri.GetPath()))
        file = url;
    else
        return false;

    // Outside the web view's own event: the download switches tabs, and the question runs an event loop.
    CallAfter([this, file] {
        const std::string address = into_u8(file);
        if (!wxURI(file).GetScheme().IsSameAs("https", false)) {
            show_error(this, _L("This link was not opened, because it isn't a secure web address."));
            return;
        }
        const bool known = std::any_of(FILE_HOSTS.begin(), FILE_HOSTS.end(),
                                       [&address](const char* host) { return FileGet::is_subdomain(address, host); });
        if (!known) {
            MessageDialog ask(this, format_wxstr(_L("Open a model from %1%?"), wxURI(file).GetServer()), _L("Open model"),
                              wxYES_NO | wxICON_QUESTION);
            if (ask.ShowModal() != wxID_YES)
                return;
        }
        // Built from the address checked above, so a crafted link can't name one file here and fetch another.
        wxGetApp().start_download("orcaslicer://open?file=" + percent_encoded(file));
    });
    return true;
}

}} // namespace Slic3r::GUI
