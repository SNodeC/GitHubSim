#include "CoreCi.h"

#include <regex>

namespace githubsim {
    std::string CoreCi::identity(const Run& run) {
        return run.inputs.at(run.file == "build.yml" ? "request_id" : run.file == "publish.yml" ? "publication_id" : "restore_id");
    }

    std::string CoreCi::base(const Run& run) {
        const std::string kind = run.file == "build.yml" ? "requests" : run.file == "publish.yml" ? "publications" : "restores";
        return "/api/v1/" + kind + "/" + urlEncode(identity(run));
    }

    Fields CoreCi::owner(const Run& run) {
        return {{"attempt", run.inputs.at("attempt")}, {"run_id", std::to_string(run.id)}, {"run_attempt", std::to_string(run.attempt)}};
    }

    Json CoreCi::artifact(const Run& run, const Json& input) {
        const auto& target = input.at("target");
        const auto family = target.at("family").get<std::string>();
        std::string version =
            input.at("version").get<std::string>() + (family == "deb" || family == "rpm" ? "-" : "-r") + input.at("revision").dump();
        if (family == "deb") {
            version += "~" + target.at("codename").get<std::string>();
        } else if (family == "rpm") {
            version += "." + target.at("disttag").get<std::string>();
        }

        const auto& pkg = input.at("package").get_ref<const std::string&>();
        const auto arch = target.at("arch").get<std::string>();
        const auto filename = pkg + "_" + version + "_" + arch + "." + family;
        Json unit;

        for (const auto* k : {"package", "version", "revision"}) {
            unit[k] = input.at(k);
        }

        Json manifest = {{"unit", unit},
                         {"request", identity(run)},
                         {"attempt", std::stoul(run.inputs.at("attempt").get<std::string>())},
                         {"target", target.at("id")},
                         {"files", {{filename, hash(input.dump())}}}};

        const Json record = {{"file", filename},
                             {"sha256", hash(input.dump())},
                             {"name", pkg},
                             {"version", version},
                             {"arch", arch},
                             {"runtime_dependencies", Json::array()},
                             {"provides", Json::array()}};

        return {{"manifest", manifest}, {"inventory", Json::array({record})}};
    }

    CoreCi::CoreCi(
        Simulator& sim, const std::filesystem::path& root, unsigned port, std::string ca, std::string secret, std::string failure)
        : sim(sim)
        , port(port)
        , ca(std::move(ca))
        , secret(std::move(secret))
        , failure(std::move(failure)) {
        require(this->failure == "artifact-unavailable" || this->failure == "artifact-invalid", "unknown publication failure class");
        const std::string workflowRepo = "SNodeC/Packages";
        const auto& packages = sim.loadRepository(root / "Packages",
                                                  workflowRepo,
                                                  {"ci/registry.json",
                                                   "ci/targets.json",
                                                   ".github/workflows/build.yml",
                                                   ".github/workflows/publish.yml",
                                                   ".github/workflows/restore.yml"},
                                                  "HEAD");

        const auto registry = Json::parse(packages.files.at("ci/registry.json"));

        for (const std::string name : registry.at("repositories")) {
            require(std::regex_match(name, std::regex("SNodeC/[A-Za-z0-9][A-Za-z0-9_.-]*")), "invalid registry name");
            sim.loadRepository(root / name.substr(7), name, {"ci/packages.json"});
        }
    }

    void CoreCi::routes(express::Router& router, const std::string& origin, const Key& key) {
        oauth(router, origin, key);
    }

    void CoreCi::claim(Run& run, const std::string& path, const Fields& fields, Finished done) {
        request(path + "/claim", fields, [this, &run, path, done](const Reply& r) {
            try {
                if (r.code == 409) {
                    run.phase = run.workflow.steps.size();
                    sim.event("claim_rejected", {{"run", run.id}});
                    done({});
                } else {
                    require(run.status != "completed" && r.code == 200, "claim HTTP " + std::to_string(r.code));
                    auto signature = mac(secret, r.stamp + "." + r.body);
                    require(std::abs(epochSeconds() - std::stoll(r.stamp)) <= 300 && r.signature.size() == signature.size() &&
                                CRYPTO_memcmp(signature.data(), r.signature.data(), signature.size()) == 0,
                            "invalid claim signature");

                    const auto grant = Json::parse(r.body);
                    require(grant.at("granted") == true && grant.at("id") == identity(run) &&
                                grant.at("attempt") == std::stoul(run.inputs.at("attempt").get<std::string>()) &&
                                grant.at("run_id") == run.id && grant.at("run_attempt") == run.attempt,
                            "incorrect claim owner");
                    request(
                        path + "/attempts/" + run.inputs.at("attempt").get<std::string>(), {}, [this, &run, done, grant](const Reply& doc) {
                            try {
                                require(doc.code == 200 && hash(doc.body) == grant.at("document_sha256").get<std::string>(),
                                        "invalid frozen document");
                                documents[run.id] = Json::parse(doc.body);
                                if (run.file == "build.yml") {
                                    const auto& input = documents.at(run.id);
                                    auto repo = input.at("repository").get<std::string>();

                                    const auto& target = input.at("target");
                                    run.labels.insert(
                                        run.labels.end(),
                                        {repo, repo.substr(repo.find('/') + 1), target.at("family"), target.at("id"), target.at("arch")});
                                }

                                sim.event("claim",
                                          {{"run", run.id}, {"id", identity(run)}, {"document_sha256", grant.at("document_sha256")}});
                                done({});
                            } catch (const std::exception& e) {
                                done(e.what());
                            }
                        });
                }
            } catch (const std::exception& e) {
                done(e.what());
            }
        });
    }

    void CoreCi::report(Run& run, Fields fields, Finished done) {
        fields.merge(owner(run));

        request(base(run) + "/report", fields, [this, &run, fields, done](const Reply& r) {
            sim.event("report", {{"run", run.id}, {"id", identity(run)}, {"fields", fields}, {"http", r.code}});
            done(r.code == 200 ? "" : "report HTTP " + std::to_string(r.code));
        });
    }

    void CoreCi::phase(Run& run, Finished done) {
        const auto& step = run.workflow.steps.at(run.phase).command;
        if (step.find("tools/common.py claim ") != std::string::npos) {
            claim(run, base(run), owner(run), done);
        } else if (step.find("tools/common.py started ") != std::string::npos) {
            report(run, {{"status", "started"}}, done);
        } else if (step.find("tools/common.py finished ") != std::string::npos || step.find("tools/publish.py") != std::string::npos ||
                   step.find("Workflow(\"restores\")") != std::string::npos) {
            auto finish = [this, &run, done](std::string error) {
                Fields fields{{"status", "finished"}};
                try {
                    require(error.empty(), error);
                    const auto& document = documents.at(run.id);
                    if (run.file == "publish.yml") {
                        fields.merge(publish(run, document));
                    } else if (run.file == "restore.yml") {
                        const auto point = document.at("target").get<std::string>();
                        const auto commit = document.at("commit").get<std::string>();
                        if (head != commit) {
                            require(refs.at(point) == commit, "rollback point moved");
                            head = commit;
                        }
                        fields.merge(Fields{{"outcome", "restored"}, {"target", point}, {"commit", head}});
                        sim.event("restore", {{"target", point}, {"head", head}});
                    } else {
                        require(!sim.fails(run), "scenario build failure");
                        auto a = artifact(run, document);
                        fields.merge(Fields{{"outcome", "built"},
                                            {"artifact_digest", hash(a.dump())},
                                            {"artifact_id", std::to_string(run.id)},
                                            {"inventory", a.at("inventory").dump()}});
                        artifacts[run.id] = std::move(a);
                    }
                } catch (const std::exception& e) {
                    error = e.what();
                    fields.merge(Fields{{"outcome", "failed"}, {"reason", error}});
                }
                documents.erase(run.id);
                report(run, fields, [done, error](std::string delivery) {
                    done(delivery.empty() ? error : delivery);
                });
            };
            if (run.file == "build.yml") {
                finish({});
            } else {
                report(run, {{"status", "started"}}, finish);
            }
        } else {
            done({});
        }
    }

    Fields CoreCi::publish(const Run& run, const Json& plan) {
        const auto publication = identity(run);
        require(plan.at("publication") == publication, "publication id mismatch");
        Json result;
        std::string commit;
        if (refs.contains(publication)) {
            commit = refs.at(publication);
            result = ledgers.at(commit).at("result");
            for (auto& item : result.at("items")) {
                if (item.at("outcome") == "published") {
                    item["outcome"] = "already published";
                }
            }
        } else {
            const auto prior = ledgers.at(head).value("result", Json::object()).value("publication", Json());
            require(plan.at("predecessor") == prior, "ledger predecessor mismatch");
            auto entries = ledgers.at(head).value("entries", Json::object());
            for (const auto& retired : plan.at("retirements")) {
                entries.erase(retired.at("item").dump() + "/" + retired.at("revision").dump());
            }
            result = {{"publication", publication}, {"items", Json::array()}, {"retirements", plan.at("retirements")}};
            for (const auto& item : plan.at("items")) {
                Json row = {{"request", item.at("request")}, {"inventory", Json::array()}};
                try {
                    const bool injected = sim.fails(run) && (failure != "artifact-unavailable" ||
                                                             unavailable.insert(item.at("request").get<std::string>()).second);
                    require(!injected, "scenario item failure");
                    const auto& a = artifacts.at(item.at("artifact_id").get<uint64_t>());
                    require(item.at("artifact_digest") == hash(a.dump()) && a.at("inventory") == item.at("inventory"),
                            "artifact identity or digest mismatch");
                    const auto& target = item.at("target");
                    const auto family = target.at("family").get<std::string>();
                    auto read = [&target](const std::string& name) {
                        return target.at(name).get<std::string>();
                    };
                    std::filesystem::path space;
                    if (family == "deb") {
                        space = std::filesystem::path("apt") / read("distribution") / "pool/main" / item.at("package").get<std::string>() /
                                read("id");
                    } else if (family == "rpm") {
                        space = std::filesystem::path("rpm") / read("distribution") / read("release") / read("arch");
                    } else {
                        space = std::filesystem::path("openwrt") / read("release") / read("arch");
                    }
                    auto inventory = a.at("inventory");
                    Json served = Json::object();
                    for (auto& split : inventory) {
                        auto path = (space / split.at("file").get<std::string>()).string();
                        split.erase("file");
                        split["path"] = path;
                        served[path] = split["served_sha256"] = split.at("sha256");
                    }
                    const auto key = item.at("item").dump() + "/" + item.at("revision").dump();
                    if (item.contains("prior_served") && item.at("prior_served") != served) {
                        row.update({{"outcome", "failed"}, {"failure", "served-digest-changed"}, {"reason", "served digest changed"}});
                    } else {
                        require(!entries.contains(key) || entries.at(key) == inventory, "immutable-conflict");
                        row.update({{"outcome", entries.contains(key) ? "already published" : "published"}, {"inventory", inventory}});
                        entries[key] = std::move(inventory);
                    }
                } catch (const std::exception& e) {
                    const std::string reason = e.what();
                    row.update({{"outcome", "failed"},
                                {"failure",
                                 reason == "scenario item failure" ? failure
                                 : reason == "immutable-conflict"  ? reason
                                                                   : "artifact-invalid"},
                                {"reason", reason}});
                }
                result.at("items").push_back(row);
            }
            const auto& rotate = plan.at("rotate");
            if (!rotate.is_null()) {
                const auto name = rotate.at("name").get<std::string>();
                require(name != publication && name != "first-y" && name != "pre-x" &&
                            refs.at(name) == rotate.at("commit").get<std::string>(),
                        "rollback point moved");
                refs.erase(name);
            }
            commit = hash(head + result.dump()).substr(0, 40);
            ledgers[commit] = {{"entries", std::move(entries)}, {"result", result}};
            refs.emplace("first-y", commit);
            refs[publication] = head = commit;

            sim.event("publication", {{"publication", publication}, {"head", head}, {"items", result.at("items")}});
        }
        return {{"outcome", "published"}, {"commit", commit}, {"result", result.dump()}};
    }
} // namespace githubsim
