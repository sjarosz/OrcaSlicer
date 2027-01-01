#pragma once

#include "GUI_Utils.hpp"
#include "ModelSiteLogins.hpp"

#include <wx/colour.h>
#include <wx/string.h>

#include <string>
#include <vector>

class Button;
class ComboBox;
class TextInput;
class wxBoxSizer;
class wxCommandEvent;
class wxRect;
class wxSizer;
class wxStaticText;
class wxWindow;

namespace Slic3r { namespace GUI {

// Green for signed in, red for failed, amber while signing in, grey without an account.
wxColour model_site_login_colour(SiteLogin::State state);
// "OAuth2", "API key" and so on, for the person.
wxString model_site_method_name(LoginMethod method);

// The accounts of the model-sharing sites: what each is signed in with, the keys and passwords to sign in with,
// and the sites the person adds or changes. What is typed for an account goes to the SecretStore's file, a site
// to model_sites.json; neither goes to the configuration file. The person is told to restart the app, which
// signs in with the changes when it starts. Check Again signs in at once.
class ModelSiteAccountsDialog : public DPIDialog
{
public:
    ModelSiteAccountsDialog(wxWindow* parent, const std::string& site);
    ~ModelSiteAccountsDialog() override;

    // The site the person asked to sign in to on its own pages, which closed the dialog; empty otherwise.
    const std::string& sign_in_site() const { return m_sign_in_site; }

protected:
    void on_dpi_changed(const wxRect& suggested_rect) override;

private:
    struct Row
    {
        const char*   field;  // of ModelSite::secret()
        bool          hidden; // a key or password: typed as dots and never shown once stored
        wxSizer*      sizer;
        TextInput*    input;
        wxStaticText* note;
    };
    Row         add_row(wxBoxSizer* to, const char* field, const wxString& label, bool hidden);
    std::string selected() const;
    void        fill_sites(const std::string& select);
    // Shows the rows the selected site signs in with, and where it stands.
    void show_site();
    void show_status();
    // Writes what was changed in the shown fields to the secrets file. True when something was changed and stored.
    bool save();
    void forget();
    void add_site();
    void edit_site();
    void on_logins_changed(wxCommandEvent& event);

    std::vector<std::string> m_ids;
    ::ComboBox*              m_site{nullptr};
    wxStaticText*            m_dot{nullptr};
    wxStaticText*            m_status{nullptr};
    wxStaticText*            m_methods{nullptr};
    wxStaticText*            m_redirect{nullptr};
    std::vector<Row>         m_rows;
    ::Button*                m_edit{nullptr};
    ::Button*                m_remove{nullptr};
    ::Button*                m_authorize{nullptr};
    ::Button*                m_sign_in{nullptr};
    wxStaticText*            m_sign_in_note{nullptr};
    std::string              m_sign_in_site;
    ::Button*                m_save{nullptr};
    ::Button*                m_forget{nullptr};
};

}} // namespace Slic3r::GUI
