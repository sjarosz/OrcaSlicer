#include "ModelSitesPanel.hpp"

#include "DownloaderFileGet.hpp"
#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MsgDialog.hpp"
#include "Widgets/WebView.hpp"
#include "format.hpp"

#include "MainFrame.hpp"
#include "ModelSiteAccountsDialog.hpp"
#include "ModelSiteLogins.hpp"
#include "ModelSites.hpp"
#include "Plater.hpp"
#include "libslic3r/AppConfig.hpp"

#include <boost/algorithm/string/predicate.hpp>
#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/cstdio.hpp>
#include <nlohmann/json.hpp>

#include <wx/base64.h>
#include <wx/buffer.h>

#include <wx/button.h>
#include <wx/choice.h>
#include <wx/defs.h>
#include <wx/event.h>
#include <wx/sizer.h>
#include <wx/srchctrl.h>
#include <wx/stattext.h>
#include <wx/time.h>
#include <wx/uri.h>
#include <wx/utils.h>
#include <wx/webview.h>

#include <algorithm>

namespace Slic3r { namespace GUI {

namespace {

// Whether the sites serve their files from the address's host. A file on any other host is opened only after a question.
bool is_file_host(const std::string& address)
{
    for (const ModelSite& site : ModelSiteLogins::instance().sites().sites()) {
        std::string home = into_u8(wxURI(from_u8(site.home)).GetServer());
        if (boost::starts_with(home, "www."))
            home.erase(0, 4);
        if (FileGet::is_subdomain(address, home) ||
            std::any_of(site.file_hosts.begin(), site.file_hosts.end(),
                        [&address](const std::string& host) { return FileGet::is_subdomain(address, host); }))
            return true;
    }
    return false;
}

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

// In every page of the tab. It fetches a file with the page's own session and posts it to the app in parts, and it
// does the same with a file the page made itself (a blob: or data: link), which a web view can't save.
const char* const PAGE_SCRIPT = R"JS((function () {
  if (window.__orcaModels) return;
  var PART = 384 * 1024, made = 0;
  function post(o) {
    o.orca_models = 1;
    try { window.webkit.messageHandlers.wx.postMessage(JSON.stringify(o)); } catch (e) {}
  }
  function part(blob, at) {
    return new Promise(function (ok, no) {
      var r = new FileReader();
      r.onload = function () { ok(r.result.slice(r.result.indexOf(',') + 1)); };
      r.onerror = function () { no(r.error); };
      r.readAsDataURL(blob.slice(at, at + PART));
    });
  }
  async function send(id, blob, name) {
    post({t: 'begin', id: id, name: String(name || '').slice(0, 300), size: blob.size});
    for (var at = 0; at < blob.size; at += PART) post({t: 'part', id: id, data: await part(blob, at)});
    post({t: 'end', id: id});
  }
  function named(reply, url) {
    var m = /filename\*?=(?:UTF-8'')?"?([^";]+)/i.exec(reply.headers.get('content-disposition') || '');
    if (m) { try { return decodeURIComponent(m[1]); } catch (e) { return m[1]; } }
    try { return decodeURIComponent(new URL(url).pathname.split('/').pop()); } catch (e) { return ''; }
  }
  async function get(id, url) {
    try {
      var reply = await fetch(url, {credentials: 'include'});
      if (!reply.ok) throw new Error(reply.status);
      await send(id, await reply.blob(), named(reply, url));
    } catch (e) { post({t: 'failed', id: id, why: String(e).slice(0, 200)}); }
  }
  function taken(a) {
    var href = String(a.href || '');
    if (!/^(blob|data):/i.test(href)) return false;
    var id = 'p' + (++made), name = a.download || 'model';
    fetch(href).then(function (r) { return r.blob(); }).then(function (b) { return send(id, b, name); })
      .catch(function (e) { post({t: 'failed', id: id, why: String(e).slice(0, 200)}); });
    return true;
  }
  var click = HTMLAnchorElement.prototype.click;
  HTMLAnchorElement.prototype.click = function () { if (!taken(this)) return click.apply(this, arguments); };
  document.addEventListener('click', function (e) {
    var a = e.target && e.target.closest && e.target.closest('a[href]');
    if (a && taken(a)) e.preventDefault();
  }, true);
  window.__orcaModels = {get: get};
})();)JS";

constexpr uint64_t LARGEST_FILE = 500ull << 20;

// A name for the file that is safe in a folder: no path, no leading dot.
std::string file_name(std::string name)
{
    for (char& c : name)
        if (c == '/' || c == '\\' || c == ':' || (unsigned char) c < 32)
            c = '_';
    while (!name.empty() && (name.front() == '.' || name.front() == ' '))
        name.erase(name.begin());
    if (name.size() > 120)
        name = name.substr(name.size() - 120);
    return name;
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
    m_words = new wxSearchCtrl(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxTE_PROCESS_ENTER);
    m_words->SetDescriptiveText(_L("Search for models"));
    auto* go = new wxButton(this, wxID_ANY, _L("Search"));
    // A site's sign-in with a passkey, or with another site's account, only works in a real browser. The site's
    // "open in slicer" link there comes back to this app.
    auto* outside = new wxButton(this, wxID_ANY, _L("Open in Browser"));
    outside->SetToolTip(_L("Opens this page in your web browser, where passkeys and other sign-ins work. "
                           "Use the model's open in slicer button there to bring it here."));
    const int gap = FromDIP(8);
    bar->Add(back, 0, wxALL | wxALIGN_CENTER_VERTICAL, gap);
    bar->Add(m_site, 0, wxTOP | wxBOTTOM | wxRIGHT | wxALIGN_CENTER_VERTICAL, gap);
    bar->Add(m_words, 1, wxTOP | wxBOTTOM | wxRIGHT | wxALIGN_CENTER_VERTICAL, gap);
    bar->Add(go, 0, wxTOP | wxBOTTOM | wxRIGHT | wxALIGN_CENTER_VERTICAL, gap);
    bar->Add(outside, 0, wxTOP | wxBOTTOM | wxRIGHT | wxALIGN_CENTER_VERTICAL, gap);

    // How the sign-in to each site went, which the app does by itself when it starts.
    auto* accounts_bar = new wxBoxSizer(wxHORIZONTAL);
    m_accounts         = new wxBoxSizer(wxHORIZONTAL);
    auto* accounts     = new wxButton(this, wxID_ANY, _L("Accounts..."));
    accounts->SetToolTip(_L("Set the account each site is signed in with, or add a site."));
    accounts_bar->Add(m_accounts, 1, wxLEFT | wxALIGN_CENTER_VERTICAL, gap);
    accounts_bar->Add(accounts, 0, wxBOTTOM | wxRIGHT | wxALIGN_CENTER_VERTICAL, gap);
    fill_sites();
    const std::string home = ModelSiteLogins::instance().sites().sites().front().home;

    m_browser = WebView::CreateWebView(this, from_u8(home));
    // The app's web views name Bambu's slicer in their user agent. MakerWorld then expects the slicer to open a
    // clicked model itself and leaves the click without a link, so here the sites get a plain browser's name.
    m_browser->SetUserAgent(model_site_browser_agent());
    m_browser->LoadURL(from_u8(home));
    auto* sizer = new wxBoxSizer(wxVERTICAL);
    sizer->Add(bar, 0, wxEXPAND);
    sizer->Add(accounts_bar, 0, wxEXPAND);
    sizer->Add(m_browser, 1, wxEXPAND);
    SetSizer(sizer);

    back->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (m_browser->CanGoBack())
            m_browser->GoBack();
    });
    go->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { search_selected(); });
    accounts->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        ModelSiteAccountsDialog dialog(this, m_ids[std::max(0, m_site->GetSelection())]);
        dialog.ShowModal();
        if (!dialog.sign_in_site().empty())
            sign_in_on_site(dialog.sign_in_site());
    });
    ModelSiteLogins::instance().Bind(EVT_MODEL_SITE_LOGINS_CHANGED, &ModelSitesPanel::on_logins_changed, this);
    // The person may just have signed in on the page, or out: ask the site again, but not at every page.
    m_browser->Bind(wxEVT_WEBVIEW_LOADED, [this](wxWebViewEvent& event) {
        event.Skip();
        ModelSiteLogins&  logins = ModelSiteLogins::instance();
        const std::string id     = m_ids[std::max(0, m_site->GetSelection())];
        const SiteLogin   login  = logins.login(id);
        const bool        asked  = login.method == LoginMethod::Session && login.state != SiteLogin::State::Pending;
        if (login.state == SiteLogin::State::SignedIn)
            m_signing_in = false;
        if (!m_press.empty()) {
            // The page may still be putting its buttons up: look for a few seconds, and press once.
            const std::string text = nlohmann::json(std::exchange(m_press, std::string())).dump();
            m_browser->RunScriptAsync(from_u8("(function(){var n=0,t=setInterval(function(){var b=Array.prototype.find.call("
                                              "document.querySelectorAll('button,a'),function(e){return e.textContent.trim()===" +
                                              text + ";});if(b||++n>16)clearInterval(t);if(b)setTimeout(function(){b.click();},700);},500);})();"));
        }
        if (asked && wxGetLocalTimeMillis() - m_session_asked > (m_signing_in ? 3000 : 60000)) {
            m_session_asked = wxGetLocalTimeMillis();
            logins.sign_in(id);
        }
    });
    outside->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        const wxString url    = m_browser->GetCurrentURL();
        const wxString scheme = wxURI(url).GetScheme().Lower();
        if (scheme == "https" || scheme == "http")
            wxLaunchDefaultBrowser(url);
    });
    m_site->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { search_selected(); });
    m_words->Bind(wxEVT_TEXT_ENTER, [this](wxCommandEvent&) { search_selected(); });
    m_words->Bind(wxEVT_SEARCHCTRL_SEARCH_BTN, [this](wxCommandEvent&) { search_selected(); });
    m_browser->Bind(wxEVT_WEBVIEW_NAVIGATING, &ModelSitesPanel::on_navigating, this);
    m_browser->Bind(wxEVT_WEBVIEW_NEWWINDOW, &ModelSitesPanel::on_new_window, this);
    m_browser->AddUserScript(PAGE_SCRIPT);
    m_browser->Bind(wxEVT_WEBVIEW_SCRIPT_MESSAGE_RECEIVED, &ModelSitesPanel::on_page_message, this);
    // A page that is gone, or was loaded before the script above, never answers: its files go to the downloader.
    m_waiting.Bind(wxEVT_TIMER, [this](wxTimerEvent&) {
        std::vector<std::string> silent;
        for (const auto& [id, transfer] : m_transfers)
            if (!transfer.begun && !transfer.url.empty())
                silent.push_back(id);
        for (const std::string& id : silent)
            give_up(id, true);
    });
}

ModelSitesPanel::~ModelSitesPanel()
{
    if (ModelSiteLogins* logins = ModelSiteLogins::existing())
        logins->Unbind(EVT_MODEL_SITE_LOGINS_CHANGED, &ModelSitesPanel::on_logins_changed, this);
    while (!m_transfers.empty())
        give_up(m_transfers.begin()->first, false);
}

std::vector<std::string> ModelSitesPanel::site_ids()
{
    std::vector<std::string> ids;
    for (const ModelSite& site : builtin_model_sites())
        ids.push_back(site.id);
    return ids;
}

void ModelSitesPanel::fill_sites()
{
    const std::string selected = m_ids.empty() ? std::string() : m_ids[std::max(0, m_site->GetSelection())];
    m_ids.clear();
    m_site->Clear();
    for (const ModelSite& site : ModelSiteLogins::instance().sites().sites()) {
        m_ids.push_back(site.id);
        m_site->Append(from_u8(site.name));
    }
    const auto found = std::find(m_ids.begin(), m_ids.end(), selected);
    m_site->SetSelection(found == m_ids.end() ? 0 : int(found - m_ids.begin()));
    show_accounts();
}

void ModelSitesPanel::show_accounts()
{
    m_accounts->Clear(true);
    const ModelSiteLogins& logins = ModelSiteLogins::instance();
    for (const ModelSite& site : logins.sites().sites()) {
        const SiteLogin login = logins.login(site.id);
        auto* dot  = new wxStaticText(this, wxID_ANY, wxString::FromUTF8("\xE2\x97\x8F"));
        auto* name = new wxStaticText(this, wxID_ANY, from_u8(site.name));
        dot->SetForegroundColour(model_site_login_colour(login.state));
        dot->SetToolTip(login.detail);
        name->SetToolTip(login.detail);
        m_accounts->Add(dot, 0, wxRIGHT | wxALIGN_CENTER_VERTICAL, FromDIP(4));
        m_accounts->Add(name, 0, wxRIGHT | wxALIGN_CENTER_VERTICAL, FromDIP(14));
    }
    Layout();
}

void ModelSitesPanel::on_logins_changed(wxCommandEvent& event)
{
    event.Skip();
    if (ModelSiteLogins::instance().sites().sites().size() != m_ids.size())
        fill_sites();
    else
        show_accounts();
}

void ModelSitesPanel::search(const std::string& site, const wxString& words)
{
    const auto found = std::find(m_ids.begin(), m_ids.end(), site);
    if (found == m_ids.end())
        return;
    m_site->SetSelection(int(found - m_ids.begin()));
    m_words->ChangeValue(words);
    search_selected();
}

void ModelSitesPanel::search_selected()
{
    const ModelSite* site = ModelSiteLogins::instance().sites().find(m_ids[std::max(0, m_site->GetSelection())]);
    if (site == nullptr)
        return;
    const wxString words = m_words->GetValue().Trim().Trim(false);
    m_browser->LoadURL(from_u8(words.empty() ? site->home : site->search + percent_encoded(words)));
}

void ModelSitesPanel::sign_in_on_site(const std::string& id)
{
    const auto       found = std::find(m_ids.begin(), m_ids.end(), id);
    const ModelSite* site  = ModelSiteLogins::instance().sites().find(id);
    if (found == m_ids.end() || site == nullptr)
        return;
    m_site->SetSelection(int(found - m_ids.begin()));
    m_signing_in = true;
    m_press      = site->login_url.empty() ? site->login_button : std::string();
    m_browser->LoadURL(from_u8(site->login_url.empty() ? site->home : site->login_url));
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
        const bool known = is_file_host(address);
        if (!known) {
            MessageDialog ask(this, format_wxstr(_L("Open a model from %1%?"), wxURI(file).GetServer()), _L("Open model"),
                              wxYES_NO | wxICON_QUESTION);
            if (ask.ShowModal() != wxID_YES)
                return;
        }
        fetch_in_page(address);
    });
    return true;
}

void ModelSitesPanel::fetch_in_page(const std::string& url)
{
    const std::string id = "a" + std::to_string(++m_asked);
    m_transfers[id].url  = url;
    const std::string quoted_id = nlohmann::json(id).dump(), quoted_url = nlohmann::json(url).dump();
    m_browser->RunScriptAsync(from_u8("void(window.__orcaModels ? window.__orcaModels.get(" + quoted_id + "," + quoted_url +
                                      ") : window.webkit.messageHandlers.wx.postMessage(JSON.stringify({orca_models:1,t:'failed',id:" +
                                      quoted_id + ",why:'no script'})))"));
    m_waiting.StartOnce(10000);
}

void ModelSitesPanel::give_up(const std::string& id, bool fall_back)
{
    const auto found = m_transfers.find(id);
    if (found == m_transfers.end())
        return;
    Transfer transfer = std::move(found->second);
    m_transfers.erase(found);
    if (transfer.file)
        std::fclose(transfer.file);
    if (!transfer.part.empty()) {
        boost::system::error_code ec;
        boost::filesystem::remove(boost::filesystem::path(transfer.part), ec);
    }
    // Built from the address take_model_link checked, so a page can't name one file there and have another fetched.
    if (fall_back && !transfer.url.empty())
        wxGetApp().start_download("orcaslicer://open?file=" + percent_encoded(from_u8(transfer.url)));
}

void ModelSitesPanel::on_page_message(wxWebViewEvent& event)
{
    const nlohmann::json message = nlohmann::json::parse(into_u8(event.GetString()), nullptr, false);
    if (!message.is_object() || !message.contains("orca_models") || !message.value("id", nlohmann::json()).is_string() ||
        !message.value("t", nlohmann::json()).is_string()) {
        BOOST_LOG_TRIVIAL(info) << "Models tab: a page sent the slicer a message: " << into_u8(event.GetString().Left(300));
        return;
    }
    const std::string id = message["id"], what = message["t"];
    auto              found = m_transfers.find(id);

    if (what == "failed") {
        BOOST_LOG_TRIVIAL(info) << "Models tab: the page could not fetch a file (" << message.value("why", std::string()).substr(0, 200)
                                << ")";
        give_up(id, true);
        return;
    }
    if (what == "begin") {
        // A fetch this panel asked for is known already; a file the page made itself ("p...") starts here.
        const bool own = found != m_transfers.end() && !found->second.begun;
        if (!own && (found != m_transfers.end() || id.empty() || id[0] != 'p' || m_transfers.size() >= 4))
            return;
        Transfer& transfer = own ? found->second : m_transfers[id];
        transfer.begun     = true;
        transfer.from      = into_u8(wxURI(m_browser->GetCurrentURL()).GetServer());
        transfer.name      = file_name(message.value("name", std::string()));
        // The page's name for a fetch asked for here may be anything; the address was already seen to be a model file.
        if (!is_model_file(from_u8(transfer.name)) && !transfer.url.empty())
            transfer.name = file_name(into_u8(wxURI::Unescape(wxURI(from_u8(transfer.url)).GetPath().AfterLast('/'))));
        transfer.size = message.value("size", nlohmann::json()).is_number_unsigned() ? message["size"].get<uint64_t>() : 0;
        transfer.folder = wxGetApp().app_config->get("download_path");
        boost::system::error_code ec;
        wxString                  problem;
        if (!is_model_file(from_u8(transfer.name)))
            problem = format_wxstr(_L("%1% is not a model file this app opens. Download it with a web browser."),
                                   from_u8(transfer.name.empty() ? std::string("?") : transfer.name));
        else if (transfer.size == 0 || transfer.size > LARGEST_FILE)
            problem = _L("That file is empty or too large to open here.");
        else if (transfer.folder.empty() || !boost::filesystem::is_directory(boost::filesystem::path(transfer.folder), ec))
            problem = _L("Could not start URL download. Destination folder is not set. Please choose destination folder in Configuration Wizard.");
        else {
            transfer.part = (boost::filesystem::path(transfer.folder) / (transfer.name + "." + id + ".part")).string();
            transfer.file = boost::nowide::fopen(transfer.part.c_str(), "wb");
            if (!transfer.file)
                problem = _L("The download has failed");
        }
        if (!problem.empty()) {
            transfer.url.clear();
            give_up(id, false);
            show_error(this, problem);
        }
        return;
    }
    if (found == m_transfers.end() || !found->second.file)
        return;
    Transfer& transfer = found->second;
    if (what == "part") {
        const wxMemoryBuffer bytes = wxBase64Decode(from_u8(message.value("data", std::string())));
        transfer.got += bytes.GetDataLen();
        if (bytes.GetDataLen() == 0 || transfer.got > transfer.size ||
            std::fwrite(bytes.GetData(), 1, bytes.GetDataLen(), transfer.file) != bytes.GetDataLen()) {
            const bool retried = !transfer.url.empty();
            give_up(id, true);
            if (!retried)
                show_error(this, _L("The download has failed"));
        }
    } else if (what == "end")
        finish(id);
}

void ModelSitesPanel::finish(const std::string& id)
{
    Transfer&  transfer = m_transfers[id];
    const bool whole    = std::fclose(transfer.file) == 0 && transfer.got == transfer.size;
    transfer.file       = nullptr;
    if (!whole) {
        const bool retried = !transfer.url.empty();
        give_up(id, true);
        if (!retried)
            show_error(this, _L("The download has failed"));
        return;
    }
    // Beside any earlier file of the same name, not over it.
    const boost::filesystem::path folder(transfer.folder), name(transfer.name);
    boost::filesystem::path       path = folder / name;
    boost::system::error_code     ec;
    for (int n = 1; boost::filesystem::exists(path, ec); ++n)
        path = folder / (name.stem().string() + " (" + std::to_string(n) + ")" + name.extension().string());
    boost::filesystem::rename(boost::filesystem::path(transfer.part), path, ec);
    const bool        moved = !ec;
    // A file the page made itself has passed no check of where it comes from yet.
    const std::string from  = transfer.url.empty() ? transfer.from : std::string();
    transfer.url.clear();
    if (moved)
        transfer.part.clear();
    give_up(id, false);
    if (!moved) {
        show_error(this, _L("The download has failed"));
        return;
    }
    BOOST_LOG_TRIVIAL(info) << "Models tab: a model file came through the page, " << path.filename().string();
    // Outside the web view's own event: opening the file switches tabs and may ask questions.
    CallAfter([this, path, from] {
        const std::string address = "https://" + from + "/";
        if (!from.empty() && !is_file_host(address)) {
            MessageDialog ask(this, format_wxstr(_L("Open a model from %1%?"), from_u8(from)), _L("Open model"), wxYES_NO | wxICON_QUESTION);
            if (ask.ShowModal() != wxID_YES) {
                boost::system::error_code gone;
                boost::filesystem::remove(path, gone);
                return;
            }
        }
        wxArrayString paths;
        paths.Add(from_u8(path.string()));
        wxGetApp().mainframe->select_tab(TAB_ID_PREPARE);
        wxGetApp().plater()->load_files(paths);
    });
}

}} // namespace Slic3r::GUI
