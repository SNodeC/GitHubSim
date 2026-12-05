#include "CoreCi.h"

#include <core/timer/Timer.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <web/http/tls/in/Client.h>

namespace githubsim {
    void CoreCi::request(const std::string& path, const Fields& fields, Receive receive) const {
        const auto body = encode(fields), stamp = std::to_string(epochSeconds());
        post(path,
             body,
             {{"Content-Type", "application/x-www-form-urlencoded"},
              {"X-CoreCI-Timestamp", stamp},
              {"X-CoreCI-Signature-256", mac(secret, stamp + "." + body)}},
             std::move(receive));
    }

    void CoreCi::completed(const std::string& webhook, const Run& run) {
        if (run.file == "publish.yml" && !webhook.empty()) {
            auto record = run.api();
            record["path"] = ".github/workflows/" + run.file;
            const auto body =
                Json{{"action", "completed"}, {"repository", {{"full_name", run.repository.name}}}, {"workflow_run", record}}.dump();
            const auto delivery = std::to_string(run.id) + "-" + std::to_string(run.attempt);
            post("/api/v1/github/webhook",
                 body,
                 {{"Content-Type", "application/json"},
                  {"X-GitHub-Event", "workflow_run"},
                  {"X-GitHub-Delivery", delivery},
                  {"X-Hub-Signature-256", mac(webhook, body)}},
                 [this, id = run.id](const Reply& reply) {
                     sim.event("workflow_run.completed", {{"run", id}, {"http", reply.code}});
                 });
        }
    }

    void CoreCi::post(const std::string& path, const std::string& body, const Fields& headers, Receive receive, unsigned retry) const {
        using Client = web::http::tls::in::Client;

        struct Exchange {
            Receive receive;
            bool verified = false;
        };

        auto exchange = std::make_shared<Exchange>(std::move(receive));

        auto done = [this, exchange, path, body, headers, retry](const Reply& reply) {
            if (exchange->receive) {
                auto f = std::move(exchange->receive);
                if ((reply.code == 0 || reply.code == 503) && retry < 3) {
                    auto resend = std::bind_front(&CoreCi::post, this, path, body, headers, std::move(f), retry + 1);
                    core::timer::Timer::singleshotTimer(std::move(resend), 1 << (retry * 2));
                } else {
                    f(reply);
                }
            }
        };

        const Client client(
            "",
            [this, exchange, done, path, body, headers](const auto& req) {
                if (exchange->verified) {
                    req->method = "POST";
                    req->url = path;
                    req->host("localhost:" + std::to_string(port));
                    req->set("Connection", "close");

                    for (const auto& [key, value] : headers) {
                        req->set(key, value);
                    }
                    req->send(
                        body,
                        [done](const auto&, const auto& res) {
                            done({std::stoi(res->statusCode),
                                  std::string(res->body.begin(), res->body.end()),
                                  res->get("X-CoreCI-Timestamp"),
                                  res->get("X-CoreCI-Signature-256")});
                        },
                        [done](const auto&, const auto&) {
                            done({});
                        });
                }
            },
            [done](const auto&) {
                done({});
            });
        client.getConfig()->setCaCert(ca);
        client.getConfig()->setSni("localhost");
        client.getConfig()->setRetry(false);
        client.getConfig()->setReconnect(false);

        client.setOnConnected([exchange](auto* connection) {
            auto* ssl = connection->getSSL();
            auto* cert = SSL_get0_peer_certificate(ssl);
            exchange->verified = cert && SSL_get_verify_result(ssl) == X509_V_OK && X509_check_host(cert, "localhost", 0, 0, nullptr) == 1;
            if (!exchange->verified) {
                connection->close();
            }
        });

        client.setOnDisconnect([done](auto*) {
            done({});
        });

        client.connect("127.0.0.1", port, [done](const auto&, const auto& state) {
            if (state != core::socket::State::OK) {
                done({});
            }
        });
    }

} // namespace githubsim
