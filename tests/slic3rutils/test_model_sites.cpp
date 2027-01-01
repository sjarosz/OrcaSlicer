#include <catch2/catch_all.hpp>

#include "slic3r/GUI/ModelSites.hpp"

#include <boost/filesystem.hpp>

#include <algorithm>
#include <optional>
#include <set>
#include <string>
#include <vector>

using namespace Slic3r::GUI;

namespace {

// A site that can sign in every way there is.
ModelSite site_with_everything()
{
    ModelSite site;
    site.id                  = "everything";
    site.name                = "Everything";
    site.home                = "https://example.com/";
    site.search              = "https://example.com/search?q=";
    site.oauth_authorize_url = "https://example.com/oauth/authorize";
    site.oauth_token_url     = "https://example.com/oauth/token";
    site.key_style           = ModelSite::KeyStyle::Bearer;
    site.password            = true;
    site.verify_url          = "https://api.example.com/me";
    site.session_url         = "https://example.com/api/me";
    site.login_url           = "https://example.com/login";
    site.login_button        = "Log In";
    return site;
}

LoginMethod planned(const ModelSite& site, const std::set<std::string>& fields)
{
    return plan_login(site, [&](const std::string& secret) {
        return std::any_of(fields.begin(), fields.end(), [&](const std::string& field) { return secret == site.secret(field.c_str()); });
    });
}

} // namespace

TEST_CASE("A site's sign-in methods are OAuth2, API key, password, session and anonymous, in that order", "[ModelSites]")
{
    CHECK(site_with_everything().methods() == std::vector<LoginMethod>{LoginMethod::OAuth2, LoginMethod::ApiKey, LoginMethod::Password,
                                                                       LoginMethod::Session, LoginMethod::Anonymous});
    ModelSite plain;
    CHECK(plain.methods() == std::vector<LoginMethod>{LoginMethod::Anonymous});
}

TEST_CASE("The sign-in is the best method whose secrets are stored", "[ModelSites]")
{
    const ModelSite site = site_with_everything();
    CHECK(planned(site, {"token", "api_key", "username", "password"}) == LoginMethod::OAuth2);
    CHECK(planned(site, {"api_key", "username", "password"}) == LoginMethod::ApiKey);
    CHECK(planned(site, {"username", "password"}) == LoginMethod::Password);
    // A user name without its password is not enough.
    CHECK(planned(site, {"username"}) == LoginMethod::Session);
    ModelSite no_session = site;
    no_session.session_url.clear();
    CHECK(planned(no_session, {}) == LoginMethod::Anonymous);
}

TEST_CASE("An API key sent with a user name needs the user name too", "[ModelSites]")
{
    ModelSite site = site_with_everything();
    site.oauth_authorize_url.clear();
    site.oauth_token_url.clear();
    site.password = false;
    site.session_url.clear();
    site.key_style = ModelSite::KeyStyle::Basic;
    CHECK(planned(site, {"api_key"}) == LoginMethod::Anonymous);
    CHECK(planned(site, {"api_key", "username"}) == LoginMethod::ApiKey);
}

TEST_CASE("Only an answer that can change is tried again", "[ModelSites]")
{
    CHECK(classify_login_answer(200) == LoginOutcome::SignedIn);
    CHECK(classify_login_answer(204) == LoginOutcome::SignedIn);
    CHECK(classify_login_answer(401) == LoginOutcome::Refused);
    CHECK(classify_login_answer(403) == LoginOutcome::Refused);
    CHECK(classify_login_answer(404) == LoginOutcome::Refused);
    CHECK(classify_login_answer(0) == LoginOutcome::Unreachable);
    CHECK(classify_login_answer(429) == LoginOutcome::Unreachable);
    CHECK(classify_login_answer(503) == LoginOutcome::Unreachable);
}

TEST_CASE("A site that can't be reached is tried a set number of times, with a longer wait each time", "[ModelSites]")
{
    LoginRetry retry;
    retry.attempts      = 3;
    retry.first_wait_ms = 1000;
    CHECK(retry.wait_ms(1) == std::optional<int>(1000));
    CHECK(retry.wait_ms(2) == std::optional<int>(2000));
    CHECK_FALSE(retry.wait_ms(3).has_value());
    retry.attempts = 1;
    CHECK_FALSE(retry.wait_ms(1).has_value());
}

TEST_CASE("The built-in sites are sound and sign in as each site allows", "[ModelSites]")
{
    const std::vector<ModelSite>& sites = builtin_model_sites();
    REQUIRE(sites.size() == 5);
    for (size_t i = 0; i < sites.size(); ++i) {
        std::vector<ModelSite> others = sites;
        others.erase(others.begin() + i);
        INFO(sites[i].id);
        CHECK(sites[i].problem(others).empty());
        CHECK(sites[i].builtin);
    }
    const auto best = [&sites](const std::string& id) {
        return std::find_if(sites.begin(), sites.end(), [&id](const ModelSite& site) { return site.id == id; })->methods().front();
    };
    CHECK(best("thingiverse") == LoginMethod::OAuth2);
    CHECK(best("cults") == LoginMethod::ApiKey);
    CHECK(best("printables") == LoginMethod::Session);
    CHECK(best("makerworld") == LoginMethod::Session);
    CHECK(best("thangs") == LoginMethod::Anonymous);
}

TEST_CASE("A site a person types is refused when it can't work", "[ModelSites]")
{
    const ModelSite good = site_with_everything();
    REQUIRE(good.problem({}).empty());
    CHECK_FALSE(good.problem({good}).empty()); // the id is taken

    ModelSite site = good;
    site.id = "Has Spaces";
    CHECK_FALSE(site.problem({}).empty());
    site = good;
    site.search = "http://example.com/search?q=";
    CHECK_FALSE(site.problem({}).empty());
    site = good;
    site.verify_url.clear(); // a key with nowhere to check it
    CHECK_FALSE(site.problem({}).empty());
    site = good;
    site.oauth_token_url.clear();
    CHECK_FALSE(site.problem({}).empty());
    site = good;
    site.key_style = ModelSite::KeyStyle::Header;
    CHECK_FALSE(site.problem({}).empty());
}

TEST_CASE("An added site is kept in the file, after the built-in ones, until it is removed", "[ModelSites]")
{
    const boost::filesystem::path file = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("orca-sites-%%%%%%%%.json");
    const size_t                  builtin = builtin_model_sites().size();
    {
        ModelSiteList list(file.string());
        REQUIRE(list.sites().size() == builtin);
        REQUIRE(list.add(site_with_everything()));
        CHECK_FALSE(list.add(site_with_everything()));
        CHECK_FALSE(list.remove("thingiverse"));
    }
    {
        ModelSiteList list(file.string());
        REQUIRE(list.sites().size() == builtin + 1);
        const ModelSite& kept = list.sites().back();
        CHECK(kept.id == "everything");
        CHECK_FALSE(kept.builtin);
        CHECK(kept.methods() == site_with_everything().methods());
        CHECK(kept.verify_url == "https://api.example.com/me");
        CHECK(kept.login_url == "https://example.com/login");
        CHECK(kept.login_button == "Log In");
        ModelSite changed = kept;
        changed.name      = "Renamed";
        changed.search    = "http://example.com/?q="; // not secure: refused, and the site stays as it was
        CHECK_FALSE(list.update(changed));
        changed.search = "https://example.com/find?q=";
        REQUIRE(list.update(changed));
        CHECK(ModelSiteList(file.string()).sites().back().name == "Renamed");
        CHECK(ModelSiteList(file.string()).sites().back().search == "https://example.com/find?q=");
        ModelSite builtin_site = list.sites().front();
        CHECK_FALSE(list.update(builtin_site));
        REQUIRE(list.remove("everything"));
    }
    CHECK(ModelSiteList(file.string()).sites().size() == builtin);
    boost::system::error_code ec;
    boost::filesystem::remove(file, ec);
}
