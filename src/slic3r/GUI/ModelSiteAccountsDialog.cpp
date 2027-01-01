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

// Asks for a site of the person's own. The kinds of signing in are the ones ModelSite knows.
class AddModelSiteDialog : public DPIDialog
{
public:
    AddModelSiteDialog(wxWindow* parent, const std::vector<ModelSite>& others)
        : DPIDialog(parent, wxID_ANY, _L("Add a Model Site"), wxDefaultPosition, wxDefaultSize, wxCAPTION | wxCLOSE_BOX), m_others(others)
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
        m_kind->SetSelection(0);
        grid->Add(m_kind, 1, wxEXPAND);
        m_check     = row(_L("Address that checks the sign-in"));
        m_header    = row(_L("Name of the key's header"));
        m_authorize = row(_L("OAuth2 authorization address"));
        m_token     = row(_L("OAuth2 token address"));
        m_scope     = row(_L("OAuth2 scope"));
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
                MessageDialog(this, _L(problem), _L("Add a Model Site"), wxOK | wxICON_WARNING).ShowModal();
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
        // The id is the name in lower-case letters and digits.
        for (const unsigned char c : site.name)
            if (std::isalnum(c))
                site.id += char(std::tolower(c));
            else if (!site.id.empty() && site.id.back() != '-')
                site.id += '-';
        while (!site.id.empty() && site.id.back() == '-')
            site.id.pop_back();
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
    m_remove = new ::Button(this, _L("Remove Site"));
    m_remove->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    top->Add(m_site, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
    top->Add(add, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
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
    m_save        = new ::Button(this, _L("Save and Sign In"));
    m_save->SetStyle(ButtonStyle::Confirm, ButtonType::Window);
    m_authorize = new ::Button(this, _L("Authorize in Browser"));
    m_authorize->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    m_forget = new ::Button(this, _L("Forget Account"));
    m_forget->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    auto* again = new ::Button(this, _L("Check Again"));
    again->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    for (::Button* button : {m_save, m_authorize, m_forget, again})
        actions->Add(button, 0, wxRIGHT, gap);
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
    m_remove->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        const std::string id = selected();
        MessageDialog     ask(this, _L("Remove this site and the account stored for it?"), _L("Remove Site"), wxYES_NO | wxICON_QUESTION);
        if (ask.ShowModal() == wxID_YES && ModelSiteLogins::instance().remove_site(id))
            fill_sites(std::string());
    });
    m_save->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { save(); });
    m_forget->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { forget(); });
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
    Row row{field, new wxBoxSizer(wxHORIZONTAL), nullptr, nullptr};
    auto* name = new wxStaticText(this, wxID_ANY, label, wxDefaultPosition, wxSize(FromDIP(150), -1));
    row.input  = new TextInput(this, wxEmptyString, wxEmptyString, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(260), -1),
                               hidden ? wxTE_PASSWORD : 0);
    row.note   = new wxStaticText(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(210), -1));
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
        row.input->GetTextCtrl()->Clear();
        const std::string name = site->secret(row.field);
        const bool        given = secrets.from_environment(name);
        row.input->Enable(!given);
        row.note->SetLabel(given ? _L("Set by an environment variable") : secrets.has(name) ? _L("Stored") : wxString());
    }
    m_redirect->Show(oauth);
    m_authorize->Show(oauth);
    m_save->Show(oauth || key || password);
    m_forget->Show(oauth || key || password);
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

void ModelSiteAccountsDialog::save()
{
    const ModelSite* site = ModelSiteLogins::instance().sites().find(selected());
    if (site == nullptr)
        return;
    bool stored = true;
    for (const Row& row : m_rows) {
        const std::string value = typed(row.input);
        if (!value.empty() && row.input->IsShown())
            stored = SecretStore::instance().set(site->secret(row.field), value) && stored;
    }
    if (!stored)
        MessageDialog(this, _L("The account could not be stored. The secrets file needs the system keychain, or a key in the "
                               "ORCA_SECRETS_KEY environment variable."), _L("Model Site Accounts"), wxOK | wxICON_WARNING).ShowModal();
    const std::string id = site->id;
    show_site();
    ModelSiteLogins::instance().sign_in(id);
}

void ModelSiteAccountsDialog::forget()
{
    const ModelSite* site = ModelSiteLogins::instance().sites().find(selected());
    if (site == nullptr)
        return;
    for (const char* field : SECRET_FIELDS)
        SecretStore::instance().erase(site->secret(field));
    const std::string id = site->id;
    show_site();
    ModelSiteLogins::instance().sign_in(id);
}

void ModelSiteAccountsDialog::add_site()
{
    AddModelSiteDialog dialog(this, ModelSiteLogins::instance().sites().sites());
    if (dialog.ShowModal() != wxID_OK)
        return;
    const ModelSite site = dialog.site();
    if (ModelSiteLogins::instance().add_site(site))
        fill_sites(site.id);
    else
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
