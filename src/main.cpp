#include "CoreCi.h"

#include <cmath>
#include <core/SNodeC.h>
#include <express/legacy/in/WebApp.h>
#include <express/tls/in/WebApp.h>
#include <iostream>

namespace {
    using githubsim::require;

    double number(const std::string& str, double maximum) {
        size_t used = 0;
        const double n = std::stod(str, &used);
        require(used == str.size() && std::isfinite(n) && n >= 0 && n <= maximum, "invalid scenario value: " + str);

        return n;
    }

    auto rules(const std::string& text, double max) {
        std::vector<std::pair<std::string, double>> result;
        std::stringstream input(text);
        std::string rule;

        while (std::getline(input, rule, ',')) {
            auto pos = rule.rfind(':');
            require(pos != std::string::npos && pos > 0, "expected pattern:value");
            result.emplace_back(rule.substr(0, pos), number(rule.substr(pos + 1), max));
        }

        return result;
    }

    bool local(const std::string& address) {
        return address == "127.0.0.1" || address == "localhost";
    }
} // namespace

int main(int argc, char** argv) {
    using namespace githubsim;

    express::tls::in::WebApp tls("githubsim");
    express::legacy::in::WebApp http("githubsim-http");
    auto* tlsConfig = tls.getConfig();
    auto* httpConfig = http.getConfig();
    tlsConfig->Local::setHost("127.0.0.1")->setPort(9443);
    httpConfig->Local::setHost("127.0.0.1")->setPort(9080);
    auto& section = static_cast<net::config::ConfigInstance&>(*tlsConfig);

    for (const auto& [name, value] : Fields{{"profile", "core-ci"},
                                            {"app-id", "123"},
                                            {"installation-id", "42"},
                                            {"transport", "tls"},
                                            {"checkouts", "."},
                                            {"callback-url", "https://localhost:9444"},
                                            {"ca-cert-file", ""},
                                            {"test-key", ""},
                                            {"callback-secret-file", ""},
                                            {"webhook-secret-file", ""},
                                            {"event-log", "events.jsonl"},
                                            {"seed", "1"},
                                            {"phase-jitter", "15"},
                                            {"deterministic", "false"},
                                            {"api-min-ms", "2000"},
                                            {"api-max-ms", "3000"},
                                            {"job-min-ms", "15000"},
                                            {"job-max-ms", "60000"},
                                            {"phase-ms", ""},
                                            {"scale", ""},
                                            {"fail-rate", "0"},
                                            {"publication-failure", "artifact-unavailable"},
                                            {"fail-rules", ""}}) {
        section.addOption("--" + name, name, "value", value, CLI::Validator());
    }

    section.required(section.getOption("--test-key"));
    section.required(section.getOption("--callback-secret-file"));

    core::SNodeC::init(argc, argv);
    const auto get = [&section](const std::string& name) {
        return section.getOption("--" + name)->as<std::string>();
    };

    std::optional<Simulator> simulator;
    std::optional<CoreCi> profile;

    if (!get("test-key").empty() && !get("callback-secret-file").empty()) {
        try {
            const bool secure = get("transport") == "tls";
            require((secure || get("transport") == "http") && get("profile") == "core-ci", "unknown transport or profile");
            require(local(tlsConfig->Local::getHost()) && local(httpConfig->Local::getHost()), "listener must use loopback");

            auto cb = snodec::auth::endpoint(get("callback-url"));
            require(cb.tls && local(cb.host) && cb.target == "/", "callback must use loopback TLS");
            std::string origin = std::string(secure ? "https" : "http") +
                                 "://localhost:" + std::to_string(secure ? tlsConfig->Local::getPort() : httpConfig->Local::getPort());

            auto key = readKey(get("test-key"));
            const auto readSecret = [&](const std::string& name) {
                std::ifstream input(get(name));
                std::string value;
                std::getline(input, value);
                require(!value.empty(), "missing " + name);
                return value;
            };
            const auto webhook = get("webhook-secret-file").empty() ? "" : readSecret("webhook-secret-file");
            Timing timing;
            timing.delayMin = number(get("api-min-ms"), 3600000);
            timing.delayMax = number(get("api-max-ms"), 3600000);
            timing.jobMin = number(get("job-min-ms"), 86400000);
            timing.jobMax = number(get("job-max-ms"), 86400000);
            require(timing.jobMin <= timing.jobMax && timing.delayMin <= timing.delayMax, "duration range reversed");
            require(get("deterministic") == "true" || get("deterministic") == "false", "invalid deterministic setting");
            timing.deterministic = get("deterministic") == "true";
            timing.labelJitter = number(get("phase-jitter"), 100);
            const auto seed = number(get("seed"), UINT32_MAX);
            require(std::floor(seed) == seed, "seed must be an integer");
            timing.seed = static_cast<unsigned>(seed);
            timing.fail = number(get("fail-rate"), 100);
            timing.durations = rules(get("phase-ms"), 86400000);
            timing.scales = rules(get("scale"), 1000);
            timing.failures = rules(get("fail-rules"), 100);

            auto& sim = simulator.emplace(timing, origin, get("event-log"));
            profile.emplace(
                sim, get("checkouts"), cb.port, get("ca-cert-file"), readSecret("callback-secret-file"), get("publication-failure"));

            express::Router router;
            sim.middleware(router);
            profile->routes(router, origin, key);
            const auto phase = std::bind_front(&CoreCi::phase, &*profile);
            const auto completed = std::bind_front(&CoreCi::completed, &*profile, webhook);
            sim.routes(router, key, get("app-id"), get("installation-id"), phase, completed);

            router.use([](const Req&, const Res& res) {
                answer(res, 404, {{"message", "not found"}});
            });

            auto listen = [&router](auto& server) {
                server.use(router);
                server.listen([](const auto&, const auto& result) {
                    if (result != core::socket::State::OK) {
                        std::cerr << "listen failed\n";
                        core::SNodeC::stop();
                    }
                });
            };

            if (secure) {
                listen(tls);
            } else {
                listen(http);
            }

            sim.event("startup", {{"origin", origin}});
        } catch (const std::exception& e) {
            std::cerr << "GitHubSim: " << e.what() << '\n';
            core::SNodeC::stop();
        }
    }

    return core::SNodeC::start();
}
