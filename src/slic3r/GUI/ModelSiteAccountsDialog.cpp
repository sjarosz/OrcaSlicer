#include "ModelSiteAccountsDialog.hpp"

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MainFrame.hpp"
#include "ModelSites.hpp"
#include "MsgDialog.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/ComboBox.hpp"
#include "Widgets/DialogButtons.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/TextInput.hpp"
#include "format.hpp"

#include "slic3r/Utils/SecretStore.hpp"

#include <wx/defs.h>
#include <wx/event.h>
#include <wx/gdicmn.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>

#include <algorithm>
#include <array>
#include <cctype>

namespace Slic3r { namespace GUI {

namespace {

constexpr std::array<const char*, 7> SECRET_FIELDS{"client_id", "client_secret", "token", "refresh_token", "api_key", "username", "password"};

std::string typed(TextInput* input) { return into_u8(input->GetTextCtrl()->GetValue().Trim().Trim(false)); }

const wxString& restart_text()
{
    static const wxString text = _L("Saved. Restart OrcaSlicer to sign in with the changes.");
    return text;
}

// Asks for a site of the person's own, or for changes to one. The kinds of signing in are the ones ModelSite knows.
class AddModelSiteDialog : public DPIDialog
{
public:
    // `editing` is the site to change, which keeps its id; null for a new one. `others` are the sites beside it.
    AddModelSiteDialog(wxWindow* parent, const std::vector<ModelSite>& others, const ModelSite* editing = nullptr)
        : DPIDialog(parent, wxID_ANY, editing ? _L("Edit Model Site") : _L("Add a Model Site"), wxDefaultPosition, wxDefaultSize,
                    wxCAPTION | wxCLOSE_BOX)
        , m_others(others)
        , m_id(editing ? editing->id : std::string())
    {
        SetBackgroundColour(*wxWHITE);
        SetFont(Label::Body_14);
        auto* sizer = new wxBoxSizer(wxVERTICAL);
        auto* grid  = new wxFlexGridSizer(2, FromDIP(8), FromDIP(10));
        grid->AddGrowableCol(1, 1);
        const auto row = [this, grid](const wxString& label) {
            grid->Add(new wxStaticText(this, wxID_ANY, label), 0, wxALIGN_CENTER_VERTICAL);
            auto* input = new TextInput(this, wxEmptyString, wxEmptyString, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(380), -1));
            grid->Add(input, 1, wxEXPAND);
            return input;
        };
        m_name   = row(_L("Name"));
        m_home   = row(_L("Home address"));
        m_search = row(_L("Search address"));
        grid->Add(new wxStaticText(this, wxID_ANY, _L("Sign-in")), 0, wxALIGN_CENTER_VERTICAL);
        m_kind = new ::ComboBox(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(380), -1), 0, nullptr, wxCB_READONLY);
        for (const wxString& kind : {_L("No account"), _L("Signed in on the site's own pages"), _L("API key, sent as a bearer token"),
                                     _L("API key, sent in a header of its own"), _L("API key, sent with a user name"),
                                     _L("User name and password"), _L("OAuth2")})
            m_kind->Append(kind);
        grid->Add(m_kind, 1, wxEXPAND);
        m_check     = row(_L("Address that checks the sign-in"));
        m_header    = row(_L("Name of the key's header"));
        m_authorize = row(_L("OAuth2 authorization address"));
        m_token     = row(_L("OAuth2 token address"));
        m_scope     = row(_L("OAuth2 scope"));
        int kind = 0;
        if (editing != nullptr) {
            const ModelSite& site = *editing;
            kind = !site.oauth_authorize_url.empty() ? 6 :
                   site.password ? 5 :
                   site.key_style == ModelSite::KeyStyle::Basic ? 4 :
                   site.key_style == ModelSite::KeyStyle::Header ? 3 :
                   site.key_style == ModelSite::KeyStyle::Bearer ? 2 :
                   !site.session_url.empty() ? 1 : 0;
            const auto fill = [](TextInput* input, const std::string& value) { input->GetTextCtrl()->ChangeValue(from_u8(value)); };
            fill(m_name, site.name);
            fill(m_home, site.home);
            fill(m_search, site.search);
            fill(m_check, kind == 1 ? site.session_url : site.verify_url);
            fill(m_header, site.key_header);
            fill(m_authorize, site.oauth_authorize_url);
            fill(m_token, site.oauth_token_url);
            fill(m_scope, site.oauth_scope);
        }
        m_kind->SetSelection(kind);
        sizer->Add(grid, 0, wxEXPAND | wxALL, FromDIP(15));
        auto* hint = new Label(this, _L("The words searched for are added to the end of the search address. The address that checks the "
                                        "sign-in must answer a signed-in request with success, and any other with 401 or 403. Leave empty "
                                        "what the kind of sign-in does not use."), LB_AUTO_WRAP);
        hint->SetMinSize(wxSize(FromDIP(560), -1));
        sizer->Add(hint, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(15));

        auto* buttons = new DialogButtons(this, {"OK", "Cancel"});
        buttons->GetOK()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            const ModelSite   made    = site();
            const std::string problem = made.problem(m_others);
            if (!problem.empty()) {
                MessageDialog(this, _L(problem), GetTitle(), wxOK | wxICON_WARNING).ShowModal();
                return;
            }
            EndModal(wxID_OK);
        });
        buttons->GetCANCEL()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); });
        sizer->Add(buttons, 0, wxEXPAND);
        SetSizerAndFit(sizer);
        CenterOnParent();
        wxGetApp().UpdateDlgDarkUI(this);
    }

    ModelSite site() const
    {
        ModelSite site;
        site.name   = typed(m_name);
        site.home   = typed(m_home);
        site.search = typed(m_search);
        // A new site's id is its name in lower-case letters and digits. A changed site keeps the one it has, which
        // its secrets are stored under.
        site.id = m_id;
        if (site.id.empty()) {
            for (const unsigned char c : site.name)
                if (std::isalnum(c))
                    site.id += char(std::tolower(c));
                else if (!site.id.empty() && site.id.back() != '-')
                    site.id += '-';
            while (!site.id.empty() && site.id.back() == '-')
                site.id.pop_back();
        }
        const int         kind  = m_kind->GetSelection();
        const std::string check = typed(m_check);
        if (kind == 1)
            site.session_url = check;
        else if (kind >= 2)
            site.verify_url = check;
        if (kind == 2)
            site.key_style = ModelSite::KeyStyle::Bearer;
        else if (kind == 3) {
            site.key_style  = ModelSite::KeyStyle::Header;
            site.key_header = typed(m_header);
        } else if (kind == 4)
            site.key_style = ModelSite::KeyStyle::Basic;
        else if (kind == 5)
            site.password = true;
        else if (kind == 6) {
            site.oauth_authorize_url = typed(m_authorize);
            site.oauth_token_url     = typed(m_token);
            site.oauth_scope         = typed(m_scope);
        }
        return site;
    }

protected:
    void on_dpi_changed(const wxRect&) override
    {
        GetSizer()->SetSizeHints(this);
        Refresh();
    }

private:
    const std::vector<ModelSite> m_others;
    const std::string            m_id;
    TextInput *m_name{nullptr}, *m_home{nullptr}, *m_search{nullptr}, *m_check{nullptr}, *m_header{nullptr}, *m_authorize{nullptr},
        *m_token{nullptr}, *m_scope{nullptr};
    ::ComboBox* m_kind{nullptr};
};

} // namespace

wxColour model_site_login_colour(SiteLogin::State state)
{
    switch (state) {
    case SiteLogin::State::SignedIn: return wxColour(0, 174, 66);
    case SiteLogin::State::Failed: return wxColour(208, 27, 27);
    case SiteLogin::State::Pending: return wxColour(240, 160, 0);
    case SiteLogin::State::Anonymous: break;
    }
    return wxColour(144, 144, 144);
}

wxString model_site_method_name(LoginMethod method)
{
    switch (method) {
    case LoginMethod::OAuth2: return _L("OAuth2");
    case LoginMethod::ApiKey: return _L("API key");
    case LoginMethod::Password: return _L("User name and password");
    case LoginMethod::Session: return _L("Signed in on the site's own pages");
    case LoginMethod::Anonymous: break;
    }
    return _L("No account");
}

ModelSiteAccountsDialog::ModelSiteAccountsDialog(wxWindow* parent, const std::string& site)
    : DPIDialog(parent ? parent : static_cast<wxWindow*>(wxGetApp().mainframe), wxID_ANY, _L("Model Site Accounts"), wxDefaultPosition,
                wxDefaultSize, wxCAPTION | wxCLOSE_BOX)
{
    SetBackgroundColour(*wxWHITE);
    SetFont(Label::Body_14);
    const int gap   = FromDIP(8);
    auto*     sizer = new wxBoxSizer(wxVERTICAL);
    auto*     body  = new wxBoxSizer(wxVERTICAL);

    auto* top = new wxBoxSizer(wxHORIZONTAL);
    m_site    = new ::ComboBox(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(220), -1), 0, nullptr, wxCB_READONLY);
    auto* add = new ::Button(this, _L("Add Site..."));
    add->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    m_edit = new ::Button(this, _L("Edit Site..."));
    m_edit->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    m_remove = new ::Button(this, _L("Remove Site"));
    m_remove->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    top->Add(m_site, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
    top->Add(add, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
    top->Add(m_edit, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
    top->Add(m_remove, 0, wxALIGN_CENTER_VERTICAL);
    body->Add(top, 0, wxEXPAND | wxBOTTOM, gap * 2);

    auto* status = new wxBoxSizer(wxHORIZONTAL);
    m_dot        = new wxStaticText(this, wxID_ANY, wxString::FromUTF8("\xE2\x97\x8F"));
    m_status     = new wxStaticText(this, wxID_ANY, wxEmptyString);
    status->Add(m_dot, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
    status->Add(m_status, 1, wxALIGN_CENTER_VERTICAL);
    body->Add(status, 0, wxEXPAND | wxBOTTOM, gap);
    m_methods = new wxStaticText(this, wxID_ANY, wxEmptyString);
    body->Add(m_methods, 0, wxEXPAND | wxBOTTOM, gap * 2);

    m_rows.push_back(add_row(body, "client_id", _L("OAuth2 client ID"), false));
    m_rows.push_back(add_row(body, "client_secret", _L("OAuth2 client secret"), true));
    m_redirect = new wxStaticText(this, wxID_ANY, format_wxstr(_L("Redirect address to register with the site: %1%"),
                                                               from_u8(ModelSiteLogins::oauth_redirect_address())));
    body->Add(m_redirect, 0, wxEXPAND | wxBOTTOM, gap);
    m_rows.push_back(add_row(body, "username", _L("User name"), false));
    m_rows.push_back(add_row(body, "api_key", _L("API key"), true));
    m_rows.push_back(add_row(body, "password", _L("Password"), true));

    auto* actions = new wxBoxSizer(wxHORIZONTAL);
    m_save        = new ::Button(this, _L("Save"));
    m_save->SetStyle(ButtonStyle::Confirm, ButtonType::Window);
    m_authorize = new ::Button(this, _L("Authorize in Browser"));
    m_authorize->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    m_sign_in = new ::Button(this, _L("Sign In on the Site"));
    m_sign_in->SetStyle(ButtonStyle::Confirm, ButtonType::Window);
    m_forget = new ::Button(this, _L("Forget Account"));
    m_forget->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    auto* again = new ::Button(this, _L("Check Again"));
    again->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    for (::Button* button : {m_sign_in, m_save, m_authorize, m_forget, again})
        actions->Add(button, 0, wxRIGHT, gap);
    m_sign_in_note = new wxStaticText(this, wxID_ANY, _L("This site has no key or password to store. Sign in on its own page, with "
                                                         "your password or an account it takes, such as Google or Apple. The "
                                                         "sign-in is kept, so the app is signed in when it next starts."));
    m_sign_in_note->Wrap(FromDIP(480));
    body->Add(m_sign_in_note, 0, wxTOP, gap);
    body->Add(actions, 0, wxTOP, gap);
    sizer->Add(body, 1, wxEXPAND | wxALL, FromDIP(15));

    auto* buttons = new DialogButtons(this, {"Close"});
    buttons->GetButtonFromIndex(0)->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CLOSE); });
    sizer->Add(buttons, 0, wxEXPAND);

    m_site->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent& event) {
        show_site();
        event.Skip();
    });
    add->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { add_site(); });
    m_edit->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { edit_site(); });
    m_remove->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        const std::string id = selected();
        MessageDialog     ask(this, _L("Remove this site and the account stored for it?"), _L("Remove Site"), wxYES_NO | wxICON_QUESTION);
        if (ask.ShowModal() == wxID_YES && ModelSiteLogins::instance().remove_site(id))
            fill_sites(std::string());
    });
    m_save->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (save())
            MessageDialog(this, restart_text(), _L("Model Site Accounts"), wxOK | wxICON_INFORMATION).ShowModal();
    });
    m_forget->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { forget(); });
    // The page opens in the Models tab behind this dialog, which is in its way.
    m_sign_in->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        m_sign_in_site = selected();
        EndModal(wxID_OK);
    });
    again->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { ModelSiteLogins::instance().sign_in(selected()); });
    m_authorize->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        save();
        if (!ModelSiteLogins::instance().authorize(selected()))
            MessageDialog(this, _L("Type the client ID the site gave your app first. If it is there, another program may be using the "
                                   "redirect address."), _L("Authorize in Browser"), wxOK | wxICON_WARNING).ShowModal();
    });
    ModelSiteLogins::instance().Bind(EVT_MODEL_SITE_LOGINS_CHANGED, &ModelSiteAccountsDialog::on_logins_changed, this);

    SetSizer(sizer);
    fill_sites(site);
    CenterOnParent();
    wxGetApp().UpdateDlgDarkUI(this);
    show_status(); // after the dark colours: the dot keeps its own
}

ModelSiteAccountsDialog::~ModelSiteAccountsDialog()
{
    if (ModelSiteLogins* logins = ModelSiteLogins::existing())
        logins->Unbind(EVT_MODEL_SITE_LOGINS_CHANGED, &ModelSiteAccountsDialog::on_logins_changed, this);
}

ModelSiteAccountsDialog::Row ModelSiteAccountsDialog::add_row(wxBoxSizer* to, const char* field, const wxString& label, bool hidden)
{
    Row row{field, hidden, new wxBoxSizer(wxHORIZONTAL), nullptr, nullptr};
    auto* name = new wxStaticText(this, wxID_ANY, label, wxDefaultPosition, wxSize(FromDIP(150), -1));
    row.input  = new TextInput(this, wxEmptyString, wxEmptyString, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(260), -1),
                               hidden ? wxTE_PASSWORD : 0);
    row.note   = new wxStaticText(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(250), -1));
    row.sizer->Add(name, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    row.sizer->Add(row.input, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    row.sizer->Add(row.note, 0, wxALIGN_CENTER_VERTICAL);
    to->Add(row.sizer, 0, wxEXPAND | wxBOTTOM, FromDIP(8));
    return row;
}

std::string ModelSiteAccountsDialog::selected() const
{
    const int at = m_site->GetSelection();
    return at >= 0 && at < int(m_ids.size()) ? m_ids[at] : std::string();
}

void ModelSiteAccountsDialog::fill_sites(const std::string& select)
{
    m_ids.clear();
    m_site->Clear();
    for (const ModelSite& site : ModelSiteLogins::instance().sites().sites()) {
        m_ids.push_back(site.id);
        m_site->Append(from_u8(site.name));
    }
    const auto found = std::find(m_ids.begin(), m_ids.end(), select);
    m_site->SetSelection(found == m_ids.end() ? 0 : int(found - m_ids.begin()));
    show_site();
}

void ModelSiteAccountsDialog::show_site()
{
    const ModelSite* site = ModelSiteLogins::instance().sites().find(selected());
    if (site == nullptr)
        return;
    const std::vector<LoginMethod> methods = site->methods();
    const auto can = [&methods](LoginMethod method) { return std::find(methods.begin(), methods.end(), method) != methods.end(); };
    const bool oauth = can(LoginMethod::OAuth2), key = can(LoginMethod::ApiKey), password = can(LoginMethod::Password);
    SecretStore& secrets = SecretStore::instance();
    for (const Row& row : m_rows) {
        const std::string field = row.field;
        const bool        shown = field == "client_id" || field == "client_secret" ? oauth :
                                  field == "api_key" ? key :
                                  field == "password" ? password : password || (key && site->key_style == ModelSite::KeyStyle::Basic);
        GetSizer()->Show(row.sizer, shown, true);
        // A name or client ID that is stored is shown, to be changed or cleared. A key or password never comes
        // back to the screen: its field stays empty, and what is typed there replaces the stored one.
        const std::string name  = site->secret(row.field);
        const bool        given = secrets.from_environment(name);
        row.input->GetTextCtrl()->ChangeValue(row.hidden || given ? wxString() : from_u8(secrets.get(name).value_or(std::string())));
        row.input->Enable(!given);
        row.note->SetLabel(given ? _L("Set by an environment variable") :
                           !secrets.has(name) ? wxString() :
                           row.hidden ? _L("Stored. Type a new one to change it.") : _L("Stored"));
    }
    const bool session = can(LoginMethod::Session);
    m_sign_in->Show(session);
    m_sign_in_note->Show(session);
    m_redirect->Show(oauth);
    m_authorize->Show(oauth);
    m_save->Show(oauth || key || password);
    m_forget->Show(oauth || key || password);
    m_edit->Enable(!site->builtin);
    m_remove->Enable(!site->builtin);
    m_methods->SetLabel(format_wxstr(_L("Best sign-in this site offers: %1%"), model_site_method_name(methods.front())));
    show_status();
    GetSizer()->SetSizeHints(this);
    Layout();
}

void ModelSiteAccountsDialog::show_status()
{
    const SiteLogin login = ModelSiteLogins::instance().login(selected());
    m_dot->SetForegroundColour(model_site_login_colour(login.state));
    m_status->SetLabel(login.detail);
    m_dot->Refresh();
    Layout();
}

bool ModelSiteAccountsDialog::save()
{
    const ModelSite* site = ModelSiteLogins::instance().sites().find(selected());
    if (site == nullptr)
        return false;
    SecretStore& secrets = SecretStore::instance();
    bool         stored = true, changed = false;
    for (const Row& row : m_rows) {
        const std::string name = site->secret(row.field), value = typed(row.input);
        // A field that is not shown, or that the environment sets, is not this dialog's to change.
        if (!row.input->IsShown() || secrets.from_environment(name) || secrets.get(name).value_or(std::string()) == value ||
            (row.hidden && value.empty()))
            continue;
        changed = true;
        stored  = secrets.set(name, value) && stored;
    }
    // A token belongs to the client it was given to.
    if (changed && stored && !secrets.has(site->secret("client_id"))) {
        secrets.erase(site->secret("token"));
        secrets.erase(site->secret("refresh_token"));
    }
    if (!stored)
        MessageDialog(this, _L("The account could not be stored. The secrets file needs the system keychain, or a key in the "
                               "ORCA_SECRETS_KEY environment variable."), _L("Model Site Accounts"), wxOK | wxICON_WARNING).ShowModal();
    show_site();
    return changed && stored;
}

void ModelSiteAccountsDialog::forget()
{
    const ModelSite* site = ModelSiteLogins::instance().sites().find(selected());
    if (site == nullptr)
        return;
    for (const char* field : SECRET_FIELDS)
        SecretStore::instance().erase(site->secret(field));
    show_site();
    MessageDialog(this, restart_text(), _L("Model Site Accounts"), wxOK | wxICON_INFORMATION).ShowModal();
}

void ModelSiteAccountsDialog::edit_site()
{
    ModelSiteLogins& logins = ModelSiteLogins::instance();
    const ModelSite* site   = logins.sites().find(selected());
    if (site == nullptr || site->builtin)
        return;
    std::vector<ModelSite> others;
    for (const ModelSite& other : logins.sites().sites())
        if (other.id != site->id)
            others.push_back(other);
    AddModelSiteDialog dialog(this, others, site);
    if (dialog.ShowModal() != wxID_OK)
        return;
    const ModelSite changed = dialog.site();
    if (!logins.update_site(changed)) {
        MessageDialog(this, _L("The site could not be saved."), _L("Edit Model Site"), wxOK | wxICON_WARNING).ShowModal();
        return;
    }
    fill_sites(changed.id);
    MessageDialog(this, restart_text(), _L("Model Site Accounts"), wxOK | wxICON_INFORMATION).ShowModal();
}

void ModelSiteAccountsDialog::add_site()
{
    AddModelSiteDialog dialog(this, ModelSiteLogins::instance().sites().sites());
    if (dialog.ShowModal() != wxID_OK)
        return;
    const ModelSite site = dialog.site();
    if (ModelSiteLogins::instance().add_site(site)) {
        fill_sites(site.id);
        MessageDialog(this, restart_text(), _L("Model Site Accounts"), wxOK | wxICON_INFORMATION).ShowModal();
    } else
        MessageDialog(this, _L("The site could not be added."), _L("Add a Model Site"), wxOK | wxICON_WARNING).ShowModal();
}

void ModelSiteAccountsDialog::on_logins_changed(wxCommandEvent& event)
{
    event.Skip();
    show_status();
}

void ModelSiteAccountsDialog::on_dpi_changed(const wxRect&)
{
    GetSizer()->SetSizeHints(this);
    Refresh();
}

}} // namespace Slic3r::GUI
