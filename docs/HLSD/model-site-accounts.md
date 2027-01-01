# Model site accounts and the secrets store

The Models tab searches model-sharing sites in a web view. The app signs in to each site by itself when it
starts, shows in the tab how that went, and keeps what it signs in with in a secrets store of its own.

## Secrets store

`SecretStore` (`src/slic3r/Utils/SecretStore.hpp`) holds API keys, tokens and passwords, which must not be in
`OrcaSlicer.conf`.

- A secret has a name such as `models.cults.api_key`. It is looked up first in the environment, as
  `ORCA_SECRET_MODELS_CULTS_API_KEY` (capitals, every other character an underscore), then in the file. The
  environment is only read: a value set there can't be changed from the app.
- The file is `secrets.json` in the configuration folder, readable by its owner only. It holds all stored
  secrets, names included, as one AES-256-GCM message.
- The file's key is 32 random bytes kept in the system keychain (service `<app key>/Secrets`). On a machine
  without a keychain, `ORCA_SECRETS_KEY` gives it: 64 hex digits, or any other text, which is hashed.
- A file that the key at hand does not open is never overwritten. Nothing is stored until the key is back or
  the file is removed.
- The store may be used from any thread. Its first use reads the keychain, which can wait for the person, so
  code that must not block does that first use on another thread.

## Sites

A `ModelSite` (`src/slic3r/GUI/ModelSites.hpp`) has an id, a name, a home address, a search address, and what
it offers for signing in. Five are built in. A person adds others in the Accounts dialog; these are kept in
`model_sites.json` in the configuration folder and hold no secrets.

A site is signed in to by the first of these that it offers and that has its secrets:

| Method | Needs | How it is checked |
|---|---|---|
| OAuth2 | `token` (from the authorization in the browser, which needs `client_id`) | request to the site's check address with the token |
| API key | `api_key`, and `username` when the key is sent as a password | request to the check address with the key |
| User name and password | `username`, `password` | request to the check address with HTTP Basic |
| Session | nothing: the person signs in on the site's own pages in the tab | request to the session address from the site's home page, with the web view's cookies |
| Anonymous | nothing | not checked |

The check address must answer a signed-in request with 2xx and any other with 401 or 403.

| Built-in site | Methods |
|---|---|
| Thingiverse | OAuth2 for an app the person registers, or that app's token as an API key |
| Cults | API key with the account's nickname |
| Printables, MakerWorld | Session |
| Thangs | Anonymous: nothing of the site says whether its session is signed in |

## Signing in

`ModelSiteLogins` (`src/slic3r/GUI/ModelSiteLogins.hpp`) signs in to every site once the app has started.

The Accounts dialog changes an account's secrets and a person's own sites. It writes them to `secrets.json`
and `model_sites.json` and tells the person to restart the app, which signs in with the changes as it starts;
Check Again signs in to the shown site at once. A stored user name or client ID is shown for editing. A stored
key or password is never shown again: its field is empty, and what is typed there replaces it.

- Nothing waits on the UI thread. The secrets are first read on a thread of their own, requests run on the
  HTTP client's threads, and a session is checked in a web view that is never shown, one site at a time.
- 2xx is signed in. 401, 403 and other 4xx are a refusal, which is final. No answer within 15 seconds, 408,
  425, 429 and 5xx are tried again after 2 and then 4 seconds, three tries in all, and then the site has failed.
- A refused OAuth2 token is renewed once with the refresh token, if there is one.
- A session that is not signed in counts as no account, unless it was signed in at the last check: then it has
  failed, which tells the person to sign in on the site again.
- The only step that involves the person is the OAuth2 authorization, which they start in the Accounts dialog.
  It opens the site in the browser and listens on `http://localhost:13647/callback` for up to five minutes.

The Models tab shows a dot per site under its search box: green signed in, red failed, amber signing in, grey
no account. The dot's tooltip and the Accounts dialog say why.

A site that signs in by its session has nothing to store. The Accounts dialog's "Sign In on the Site" closes
the dialog and shows the site's sign-in page in the Models tab, where the person signs in as the site allows,
with a password or with another account it takes. The page is the site's `login_url`; a site whose sign-in
page has no address of its own (its address carries a ticket the home page makes) is reached by loading
`home` and pressing the control with the text `login_button`. Until the site answers that the session is
signed in, it is asked again after each page that loads. The web view keeps the session's cookies, so the
check at the next launch finds the person signed in.

The Models tab's own pages use the session of the web view. A token or key is checked and kept for the app's
requests to the site's API; it does not sign the site's pages in.
