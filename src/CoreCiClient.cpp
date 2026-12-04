#include "CoreCi.h"

#include <core/timer/Timer.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <web/http/tls/in/Client.h>

namespace githubsim {
    void CoreCi::request(const std::string& path, const Fields& fields, Receive receive, unsigned retry) const {
        using Client = web::http::tls::in::Client;

        struct Exchange {
            Receive receive;
            bool verified = false;
        };

        auto exchange = std::make_shared<Exchange>();

        auto done = [this, exchange, path, fields, retry](const Reply& reply) {
            if (exchange->receive) {
                auto f = std::move(exchange->receive);
                if ((reply.code == 0 || reply.code == 503) && retry < 3) {
                    core::timer::Timer::singleshotTimer(
                        [this, path, fields, retry, f] {
                            request(path, fields, f, retry + 1);
                        },
                        1 << (retry * 2));
                } else {
                    f(reply);
                }
            }
        };
        exchange->receive = std::move(receive);

        const auto body = encode(fields);

        const Client client(
            "",
            [this, exchange, done, path, body](const auto& req) {
                if (exchange->verified) {
                    req->method = body.empty() ? "GET" : "POST";
                    req->url = path;
                    req->host("localhost:" + std::to_string(port));
                    req->set("Connection", "close");

                    if (!body.empty()) {
                        const auto stamp = std::to_string(epochSeconds());
                        req->set("Content-Type", "application/x-www-form-urlencoded");
                        req->set("X-CoreCI-Timestamp", stamp);
                        req->set("X-CoreCI-Signature-256", mac(secret, stamp + "." + body));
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
