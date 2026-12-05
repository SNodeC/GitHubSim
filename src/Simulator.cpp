#include "Simulator.h"

#include <core/timer/Timer.h>
#include <fnmatch.h>
#include <iomanip>
#include <sstream>

namespace githubsim {
    namespace {
        double match(const std::vector<std::pair<std::string, double>>& rules, const std::vector<std::string>& labels, double fallback) {
            for (const auto& [pattern, value] : rules) {
                if (std::ranges::any_of(labels, [&](const auto& label) {
                        return fnmatch(pattern.c_str(), label.c_str(), 0) == 0;
                    })) {
                    fallback = value;
                }
            }

            return fallback;
        }

        std::string utc(time_t t) {
            char value[24]{};
            tm result{};
            gmtime_r(&t, &result);
            strftime(value, sizeof(value), "%FT%TZ", &result);

            return value;
        }
    } // namespace

    double Timing::sample(const Run& run, const std::string& purpose) const {
        // Bind each draw to a logical workflow invocation so API traffic cannot change the outcome.
        const auto digest = hash(Json::array({seed, run.repository.name, run.file, run.inputs, run.attempt, purpose}).dump());
        return static_cast<double>(std::stoull(digest.substr(0, 13), nullptr, 16)) / 4503599627370496.0;
    }

    bool Timing::fails(const Run& run) const {
        return 100 * sample(run, "failure") < match(failures, run.labels, fail);
    }

    double Timing::milliseconds(const Run& run) const {
        const auto& label = run.workflow.steps.at(run.phase).label;
        const auto fraction = deterministic ? 0.0 : sample(run, std::to_string(run.phase));
        const auto fallback = (jobMin + (jobMax - jobMin) * fraction) / run.workflow.steps.size();
        const auto override = match(durations, {label}, -1);
        const auto jitter = deterministic ? 1.0 : 1.0 + (2 * fraction - 1) * labelJitter / 100;
        return (override < 0 ? fallback : override * jitter) * match(scales, run.labels, 1.0);
    }

    Json Run::api() const {
        return {{"id", id},
                {"name", workflow.name},
                {"display_title", title},
                {"head_branch", branch},
                {"event", "workflow_dispatch"},
                {"created_at", utc(created)},
                {"status", status},
                {"conclusion", conclusion.empty() ? Json(nullptr) : Json(conclusion)},
                {"run_attempt", attempt}};
    }

    Simulator::Simulator(Timing config, std::string origin, const std::string& path)
        : timing(std::move(config))
        , random(timing.seed)
        , origin(std::move(origin))
        , log(path) {
        require(log.good(), "cannot open event log");
    }

    const Repository& Simulator::loadRepository(const std::filesystem::path& directory,
                                                const std::string& fullName,
                                                const std::vector<std::string>& paths,
                                                const std::string& revision) {
        return repos.try_emplace(fullName, directory, fullName, paths, revision).first->second;
    }

    void Simulator::middleware(express::Router& router) {
        router.use([this](const Req& req, const Res& res, express::Next& next) {
            const bool repository = req->path.starts_with("/repos/");
            std::uniform_real_distribution<double> milliseconds(timing.delayMin, timing.deterministic ? timing.delayMin : timing.delayMax);

            core::timer::Timer::singleshotTimer(
                [this, req, res, next, repository] {
                    if (res->isConnected()) {
                        try {
                            const auto& bearer = req->get("Authorization");
                            if (repository && (!bearer.starts_with("Bearer ") || !tokens.contains(bearer.substr(7)) ||
                                               tokens.at(bearer.substr(7)) <= epochSeconds())) {
                                answer(res, 401, {{"message", "installation token required"}});
                            } else {
                                next();
                            }
                        } catch (const std::out_of_range&) {
                            answer(res, 404, {{"message", "resource not found"}});
                        } catch (const std::exception& e) {
                            answer(res, 400, {{"message", e.what()}});
                        }
                    }
                },
                repository || req->path.starts_with("/app/") ? milliseconds(random) / 1000 : 0);
        });
    }

    void Simulator::event(std::string name, Json facts) {
        facts["event"] = name;
        facts["timestamp"] = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
        log << facts.dump() << std::endl;
    }

    bool Simulator::fails(const Run& run) const {
        return timing.fails(run);
    }

    const Repository& Simulator::repo(const Req& req) const {
        return repos.at(req->param("owner") + "/" + req->param("repo"));
    }

    Run& Simulator::findRun(const Req& req) {
        auto& run = runs.at(std::stoull(req->param("run"))).back();
        require(run.repository.name == repo(req).name, "wrong repository");

        return run;
    }

    void Simulator::page(const Req& req, const Res& res, const Json& rows, const std::string& field) const {
        auto query = req->queries;
        const auto size = std::stoul(query.contains("per_page") ? query.at("per_page") : "30");
        const auto number = std::stoul(query.contains("page") ? query.at("page") : "1");
        require(size >= 1 && size <= 100 && number >= 1 && number <= UINT32_MAX, "invalid page");
        Json data = Json::array();

        for (size_t i = (number - 1) * size; i < std::min(number * size, rows.size()); ++i) {
            data.push_back(rows.at(i));
        }
        if (number * size < rows.size()) {
            query["page"] = std::to_string(number + 1);
            res->set("Link", "<" + origin + req->originalPath + "?" + encode(query) + ">; rel=\"next\"");
        }
        answer(res, 200, field.empty() ? data : Json{{field, data}, {"total_count", rows.size()}});
    }

    void Simulator::finish(Run& run, const std::string& conclusion) {
        if (run.status != "completed") {
            run.status = "completed";
            run.conclusion = conclusion;
            onCompleted(run);
            event("outcome", {{"run", run.id}, {"conclusion", conclusion}, {"attempt", run.attempt}, {"inputs", run.inputs}});
        }
    }

    void Simulator::advance(Run& run) {
        if (run.status != "completed") {
            if (run.phase == run.workflow.steps.size()) {
                finish(run, "success");
            } else {
                run.status = "in_progress";

                const auto& label = run.workflow.steps.at(run.phase).label;
                event("phase", {{"run", run.id}, {"index", run.phase}, {"label", label}});

                onPhase(run, [this, &run](std::string error) {
                    if (run.status != "completed") {
                        if (!error.empty()) {
                            event("error", {{"run", run.id}, {"reason", error}});
                            finish(run, "failure");
                        } else if (run.phase == run.workflow.steps.size()) {
                            finish(run, "success");
                        } else {
                            const auto ms = timing.milliseconds(run);

                            ++run.phase;

                            core::timer::Timer::singleshotTimer(
                                [this, &run] {
                                    advance(run);
                                },
                                ms / 1000);
                        }
                    }
                });
            }
        }
    }

    void Simulator::routes(express::Router& router,
                           const Key& key,
                           const std::string& appId,
                           const std::string& installationId,
                           std::function<void(Run&, Finished)> phase,
                           std::function<void(const Run&)> completed) {
        onPhase = std::move(phase);
        onCompleted = std::move(completed);

        router.post("/app/installations/" + installationId + "/access_tokens", [this, appId, key](const Req& req, const Res& res) {
            bool valid = false;
            try {
                const auto auth = req->get("Authorization");
                require(auth.starts_with("Bearer "), "no bearer");
                const auto claims = verifyToken(auth.substr(7), key);
                valid = claims.at("iss") == appId && claims.at("iat") <= epochSeconds() + 60 && claims.at("exp") <= epochSeconds() + 660;
            } catch (const std::exception&) {
            }

            if (valid) {
                std::erase_if(tokens, [](const auto& entry) {
                    return entry.second <= epochSeconds();
                });
                auto token = snodec::auth::randomToken();
                tokens[token] = epochSeconds() + 3600;
                answer(res, 201, {{"token", token}, {"expires_at", utc(tokens.at(token))}});
            } else {
                answer(res, 401, {{"message", "invalid app JWT"}});
            }
        });

        const std::string base = "/repos/:owner/:repo";

        router.get(base, [this](const Req& req, const Res& res) {
            const auto& r = repo(req);
            answer(res, 200, {{"full_name", r.name}, {"default_branch", r.branch}});
        });

        router.get(base + "/commits/:ref", [this](const Req& req, const Res& res) {
            const auto& r = repo(req);
            const auto ref = req->param("ref");
            std::string sha;
            if (ref == r.branch || ref == r.tip) {
                sha = r.tip;
            } else {
                for (const auto& tag : r.tags) {
                    if (tag.at("name") == ref || tag.at("commit").at("sha") == ref) {
                        sha = tag.at("commit").at("sha");
                    }
                }
            }
            answer(res, sha.empty() ? 404 : 200, {{"sha", sha}});
        });

        router.get(base + "/tags", [this](const Req& req, const Res& res) {
            page(req, res, repo(req).tags, "");
        });
        auto contents = [this](const Req& req, const Res& res) {
            const auto& r = repo(req);
            auto ref = req->query("ref");
            require(ref.empty() || ref == r.tip || ref == r.branch, "unknown contents ref");
            const auto& path = req->param("0");
            if (path.empty()) {
                answer(res, 200, r.root);
            } else {
                const auto& raw = r.files.at(path);
                if (req->get("Accept").find("raw") != std::string::npos) {
                    res->set("Content-Type", "application/octet-stream").send(raw);
                } else {
                    auto data = snodec::auth::base64Url(raw);
                    std::replace(data.begin(), data.end(), '-', '+');
                    std::replace(data.begin(), data.end(), '_', '/');
                    data.append((4 - data.size() % 4) % 4, '=');
                    answer(res, 200, {{"type", "file"}, {"path", path}, {"encoding", "base64"}, {"content", data}});
                }
            }
        };

        router.get(base + "/contents/", contents);

        router.get(base + "/contents/*", contents);

        router.get(base + "/actions/workflows/:file/runs", [this](const Req& req, const Res& res) {
            Json rows = Json::array();

            for (auto it = runs.rbegin(); it != runs.rend(); ++it) {
                const auto& r = it->second.back();
                if (r.repository.name == repo(req).name && r.file == req->param("file") &&
                    (req->query("branch").empty() || req->query("branch") == r.branch) &&
                    (req->query("event").empty() || req->query("event") == "workflow_dispatch")) {
                    rows.push_back(r.api());
                }
            }
            page(req, res, rows, "workflow_runs");
        });

        router.post(base + "/actions/workflows/:file/dispatches", [this](const Req& req, const Res& res) {
            const auto body = Json::parse(req->body);
            const auto& r = repo(req);
            auto file = req->param("file");
            const auto& wf = r.workflows.at(file);
            require(body.at("ref") == r.branch, "unknown dispatch ref");
            auto inputs = body.value("inputs", Json::object());

            for (const auto& [name, val] : inputs.items()) {
                require(wf.inputs.contains(name) && val.is_string(), "unknown or invalid workflow input");
            }

            for (const auto& [name, spec] : wf.inputs.items()) {
                if (!inputs.contains(name) && spec.contains("default")) {
                    inputs[name] = spec.at("default");
                }
                require(inputs.contains(name) || spec.value("required", "false") != "true", "missing workflow input");
                if (inputs.contains(name) && spec.contains("options")) {
                    const auto& opts = spec.at("options");
                    require(std::find(opts.begin(), opts.end(), inputs[name]) != opts.end(), "invalid workflow choice");
                }
            }

            auto id = runs.size() + 1;
            auto& run = runs[id].emplace_back(Run{id, r, wf, file, r.branch, wf.display(inputs), "queued", {}, inputs, {file, r.name}});

            run.inputs.erase("title");
            event("dispatch", {{"run", id}, {"file", file}, {"inputs", inputs}});
            event("run_created", run.api());

            if (body.value("return_run_details", false)) {
                answer(
                    res, 200, {{"workflow_run_id", id}, {"run_url", origin + "/repos/" + r.name + "/actions/runs/" + std::to_string(id)}});
            } else {
                res->status(204).end();
            }
            core::timer::Timer::singleshotTimer(
                [this, &run] {
                    advance(run);
                },
                0.001);
        });

        const auto path = base + "/actions/runs/:run";

        router.get(path, [this](const Req& req, const Res& res) {
            answer(res, 200, findRun(req).api());
        });

        router.get(path + "/attempts/:attempt", [this](const Req& req, const Res& res) {
            auto& run = findRun(req);

            auto attempt = std::stoul(req->param("attempt"));
            if (attempt > 0 && attempt <= run.attempt) {
                answer(res, 200, runs.at(run.id).at(attempt - 1).api());
            } else {
                answer(res, 404, {{"message", "unknown attempt"}});
            }
        });

        router.post(path + "/rerun", [this](const Req& req, const Res& res) {
            const auto& previous = findRun(req);
            if (previous.status == "completed") {
                auto& run = runs.at(previous.id).emplace_back(previous);
                ++run.attempt;
                run.phase = 0;
                run.status = "queued";
                run.conclusion.clear();
                event("run_created", run.api());
                answer(res, 201, Json::object());
                advance(run);
            } else {
                answer(res, 409, {{"message", "run still active"}});
            }
        });

        router.post(path + "/cancel", [this](const Req& req, const Res& res) {
            auto& run = findRun(req);

            if (run.status == "completed") {
                answer(res, 409, {{"message", "already completed"}});
            } else {
                finish(run, "cancelled");
                answer(res, 202, Json::object());
            }
        });
    }

} // namespace githubsim
