#include "CoreCi.h"

namespace githubsim {
    void CoreCi::oauth(express::Router& router, const std::string& origin, const Key& key) {
        const auto redirect = "https://localhost:" + std::to_string(port) + "/auth/callback";

        router.get("/oauth2/authorize", [this, redirect](const Req& req, const Res& res) {
            const auto& q = req->queries;
            require(q.at("client_id") == "coreci-test" && q.at("redirect_uri") == redirect && q.at("response_type") == "code" &&
                        q.at("code_challenge_method") == "S256" && !q.at("state").empty() && !q.at("nonce").empty(),
                    "invalid local authorization");

            auto code = snodec::auth::randomToken();
            codes[code] = q;
            res->redirect(302, redirect + "?" + encode({{"code", code}, {"state", q.at("state")}}));
        });

        router.post("/oauth2/token", [this, redirect, origin, key](const Req& req, const Res& res) {
            const auto f = decode(std::string(req->body.begin(), req->body.end()));
            Fields data;
            if (f.at("grant_type") == "authorization_code") {
                auto code = codes.extract(f.at("code"));
                require(!code.empty(), "unknown code");
                data = std::move(code.mapped());
                require(f.at("redirect_uri") == redirect && snodec::auth::sha256(f.at("code_verifier")) == data.at("code_challenge"),
                        "PKCE mismatch");
            } else {
                require(f.at("grant_type") == "refresh_token", "unknown grant");
                auto token = refresh.extract(f.at("refresh_token"));
                require(!token.empty(), "invalid refresh token");
                data = std::move(token.mapped());
            }

            auto now = epochSeconds();
            Json claims = {{"iss", origin},
                           {"aud", "coreci-test"},
                           {"sub", "simulator"},
                           {"sid", "local-session"},
                           {"email", "simulator@example.invalid"},
                           {"username", "Simulator"},
                           {"scope", {"openid", "profile", "email"}},
                           {"exp", now + 3600},
                           {"nbf", now},
                           {"iat", now},
                           {"mfa_verified", true},
                           {"token_use", "access"}};

            auto access = signToken({{"alg", "RS256"}, {"typ", "at+jwt"}}, claims, key);
            claims.update({{"nonce", data.at("nonce")}, {"acr", "urn:snodec:acr:mfa"}, {"token_use", "id"}});

            auto next = snodec::auth::randomToken();
            refresh[next] = data;
            answer(res,
                   200,
                   {{"access_token", access},
                    {"id_token", signToken({{"alg", "RS256"}, {"typ", "JWT"}}, claims, key)},
                    {"token_type", "Bearer"},
                    {"expires_in", 3600},
                    {"refresh_token", next},
                    {"refresh_retry", true}});
        });

        router.post("/oauth2/introspect", [origin, key](const Req& req, const Res& res) {
            Json response = {{"active", false}};
            try {
                auto f = decode(std::string(req->body.begin(), req->body.end()));
                auto claims = verifyToken(f.at("token"), key);
                if (claims.at("iss") == origin && claims.at("token_use") == "access" && claims.at("aud") == "coreci-test") {
                    response = {{"active", true}, {"sub", claims.at("sub")}, {"sid", claims.at("sid")}, {"mfa_verified", true}};
                }
            } catch (const std::exception&) {
            }
            answer(res, 200, response);
        });
    }

} // namespace githubsim
