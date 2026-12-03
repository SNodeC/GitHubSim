#include "CoreCi.h"

#include <regex>

namespace githubsim {
    bool CoreCi::publishing(const Run& run) {
        return run.file == "publish.yml";
    }

    std::string CoreCi::identity(const Run& run) {
        return run.inputs.at(publishing(run) ? "publication_id" : "request_id");
    }

    std::string CoreCi::base(const Run& run) {
        return "/api/v1/" + std::string(publishing(run) ? "publications" : "requests") + "/" + urlEncode(identity(run));
    }

    Fields CoreCi::owner(const Run& run) {
        return {{"attempt", run.inputs.at("attempt")}, {"run_id", std::to_string(run.id)}, {"run_attempt", std::to_string(run.attempt)}};
    }

    Json CoreCi::artifact(const Json& doc) {
        const auto& input = doc.at("inputs");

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
                         {"request", doc.at("request")},
                         {"attempt", doc.at("attempt")},
                         {"target", target.at("id")},
                         {"files", {{filename, hash(input.dump())}}}};

        const Json record = {
            {"name", pkg}, {"version", version}, {"arch", arch}, {"runtime_dependencies", Json::array()}, {"provides", Json::array()}};

        return {{"manifest", manifest}, {"inventory", Json::array({record})}};
    }

    CoreCi::CoreCi(Simulator& sim, const std::filesystem::path& root, unsigned port, std::string ca, std::string secret)
        : sim(sim)
        , port(port)
        , ca(std::move(ca))
        , secret(std::move(secret)) {
        const std::string workflowRepo = "SNodeC/Packages";
        const auto& packages =
            sim.loadRepository(root / "Packages",
                               workflowRepo,
                               {"ci/registry.json", "ci/targets.json", ".github/workflows/build.yml", ".github/workflows/publish.yml"});

        const auto registry = Json::parse(packages.files.at("ci/registry.json"));

        for (const std::string name : registry.at("repositories")) {
            require(std::regex_match(name, std::regex("SNodeC/[A-Za-z0-9][A-Za-z0-9_.-]*")), "invalid registry name");
            sim.loadRepository(root / name.substr(7), name, {"ci/packages.json"});
        }
    }

    void CoreCi::routes(express::Router& router, const std::string& origin, const Key& key) {
        const std::string prefix = "/repos/SNodeC/Packages";

        router.get(prefix + "/git/ref/heads/feed", [this](const Req&, const Res& res) {
            answer(res, 200, {{"ref", "refs/heads/feed"}, {"object", {{"sha", head}}}});
        });

        router.get(prefix + "/git/matching-refs/snapshots/*", [this](const Req& req, const Res& res) {
            Json result = Json::array();
            auto prefix = req->originalPath.substr(req->originalPath.find("/git/matching-refs/") + 19);

            for (const auto& [ref, sha] : refs) {
                if (ref.starts_with("refs/" + prefix)) {
                    result.push_back({{"ref", ref}, {"object", {{"sha", sha}}}});
                }
            }
            answer(res, 200, result);
        });

        router.get(prefix + "/contents/publications.json", [this](const Req& req, const Res& res) {
            answer(res, 200, ledgers.at(req->query("ref")));
        });

        oauth(router, origin, key);
    }

    void CoreCi::claim(Run& run, const std::string& path, const Fields& fields, Finished done) {
        request(path + "/claim", fields, [this, &run, path, done](const Reply& r) {
            try {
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
                request(path + "/attempts/" + run.inputs.at("attempt").get<std::string>(), {}, [this, &run, done, grant](const Reply& doc) {
                    try {
                        require(doc.code == 200 && hash(doc.body) == grant.at("document_sha256").get<std::string>(),
                                "invalid frozen document");
                        documents[run.id] = Json::parse(doc.body);
                        if (!publishing(run)) {
                            const auto& input = documents.at(run.id).at("inputs");
                            auto repo = input.at("repo").get<std::string>();

                            const auto& target = input.at("target");
                            run.labels.insert(
                                run.labels.end(),
                                {repo, repo.substr(repo.find('/') + 1), target.at("family"), target.at("id"), target.at("arch")});
                        }

                        sim.event("claim", {{"run", run.id}, {"id", identity(run)}, {"document_sha256", grant.at("document_sha256")}});
                        done({});
                    } catch (const std::exception& e) {
                        done(e.what());
                    }
                });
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
        } else if (step.find("tools/common.py finished ") != std::string::npos || step.find("tools/publish.py") != std::string::npos) {
            auto finish = [this, &run, done](std::string startError) {
                Fields fields{{"status", "finished"}};
                std::string reason = startError;
                try {
                    require(startError.empty(), startError);
                    require(!sim.fails(run), "scenario failure");
                    if (publishing(run)) {
                        publish(documents.at(run.id));
                        fields["outcome"] = "published";
                    } else {
                        auto a = artifact(documents.at(run.id));
                        fields["outcome"] = "built";
                        fields["artifact_digest"] = hash(a.dump());
                        fields["artifact_id"] = std::to_string(run.id);
                        fields["inventory"] = a.at("inventory").dump();
                        artifacts[run.id] = std::move(a);
                    }
                } catch (const std::exception& e) {
                    reason = e.what();
                    fields["outcome"] = "failed";
                    fields["reason"] = reason;
                }
                documents.erase(run.id);
                auto finishReport = [this, &run, fields, done, reason](std::string receiptError) {
                    if (receiptError.empty()) {
                        report(run, fields, [done, reason](std::string error) {
                            done(error.empty() ? reason : error);
                        });
                    } else {
                        done(std::move(receiptError));
                    }
                };

                if (publishing(run) && reason.empty()) {
                    if (run.inputs.value("fault", "none") == "after_push") {
                        done("simulated interruption after publication");
                    } else {
                        reportReceipts(run, head, 0, std::move(finishReport));
                    }
                } else {
                    finishReport({});
                }
            };
            if (publishing(run)) {
                report(run, {{"status", "started"}}, finish);
            } else {
                finish({});
            }
        } else {
            done({});
        }
    }

    void CoreCi::reportReceipts(Run& run, const std::string& commit, size_t index, Finished done) {
        const auto& receipts = ledgers.at(commit).at("receipts");
        while (index < receipts.size() && receipts[index].at("publication") != identity(run)) {
            ++index;
        }

        if (index == receipts.size()) {
            done({});
        } else {
            report(run,
                   {{"status", "item"}, {"feed_commit", commit}, {"receipt", receipts[index].dump()}},
                   [this, &run, commit, index, done](std::string error) {
                       if (error.empty() && run.status != "completed") {
                           reportReceipts(run, commit, index + 1, done);
                       } else {
                           done(error.empty() ? "run cancelled" : std::move(error));
                       }
                   });
        }
    }

    void CoreCi::publish(const Json& plan) {
        require(plan.at("expected_head") == head && plan.at("feed_branch") == "feed" && plan.at("deadline") > epochSeconds(),
                "feed lease or deadline");
        const auto pub = plan.at("publication").get<std::string>();
        const auto snapshot = "refs/snapshots/feed/" + pub;
        require(!refs.contains(snapshot), "duplicate snapshot");

        auto nextRefs = refs;

        for (const std::string ref : plan.at("delete_snapshots")) {
            require(ref.starts_with("refs/snapshots/feed/") && ref != "refs/snapshots/feed/pre-x" && nextRefs.at(ref) != head,
                    "invalid snapshot deletion");
            nextRefs.erase(ref);
        }

        auto ledger = ledgers.at(head);
        if (ledger.is_array()) {
            ledger = {{"entries", Json::array()}, {"receipts", Json::array()}, {"by_hash", Json::object()}, {"legacy", Json::array()}};
        }

        auto& entries = ledger.at("entries");
        auto& receipts = ledger.at("receipts");

        const auto& acks = plan.at("acknowledged_receipts");
        receipts.erase(std::remove_if(receipts.begin(),
                                      receipts.end(),
                                      [&](const auto& r) {
                                          auto key = Json::array({r.at("publication"), r.at("attempt"), r.at("request")});

                                          return std::find(acks.begin(), acks.end(), key) != acks.end();
                                      }),
                       receipts.end());

        const auto& retired = plan.at("retirements");
        entries.erase(std::remove_if(entries.begin(),
                                     entries.end(),
                                     [&](const auto& e) {
                                         auto id =
                                             Json::array({e.at("package"), e.at("version"), e.at("revision"), e.at("target").at("id")});

                                         return std::find(retired.begin(), retired.end(), id) != retired.end();
                                     }),
                      entries.end());

        for (const auto& item : plan.at("items")) {
            Json receipt = {{"publication", pub},
                            {"attempt", plan.at("attempt")},
                            {"request", item.at("request")},
                            {"revision", item.at("revision")},
                            {"identity", item.at("identity")},
                            {"artifact_digest", item.at("artifact_digest")}};
            try {
                const auto& a = artifacts.at(item.at("artifact_id").get<uint64_t>());
                require(hash(a.dump()) == item.at("artifact_digest").get<std::string>() && a.at("inventory") == item.at("inventory") &&
                            a.at("manifest").at("request") == item.at("request") && a.at("manifest").at("attempt") == item.at("attempt") &&
                            a.at("manifest").at("target") == item.at("target").at("id"),
                        "artifact identity or digest mismatch");

                Json entry;

                for (const auto* k : {"package",
                                      "version",
                                      "revision",
                                      "target",
                                      "identity",
                                      "repo",
                                      "commit",
                                      "ci_commit",
                                      "bindings",
                                      "closure",
                                      "openwrt_register"}) {
                    entry[k] = item.at(k);
                }

                auto inventory = a.at("inventory");
                const auto& files = a.at("manifest").at("files");

                auto& native = inventory[0];
                const auto& target = item.at("target");
                std::filesystem::path space;
                if (target.at("family") == "deb") {
                    space = std::filesystem::path("apt") / target.at("distribution").get<std::string>() / "pool/main" /
                            item.at("package").get<std::string>() / target.at("id").get<std::string>();
                } else if (target.at("family") == "rpm") {
                    space = std::filesystem::path("rpm") / target.at("distribution").get<std::string>() /
                            target.at("release").get<std::string>() / target.at("arch").get<std::string>();
                } else {
                    space =
                        std::filesystem::path("openwrt") / target.at("release").get<std::string>() / target.at("arch").get<std::string>();
                }
                native["path"] = (space / files.begin().key()).string();
                native["sha256"] = files.begin().value();
                native["served_sha256"] = native["sha256"];
                entry["inventory"] = inventory;
                entry["published_at"] = epochSeconds();
                entries.push_back(entry);
                receipt.update({{"outcome", "published"}, {"inventory", inventory}});
            } catch (const std::exception& e) {
                receipt.update({{"outcome", "failed"}, {"reason", e.what()}, {"failure", "malformed-artifact"}});
            }
            receipts.push_back(receipt);
        }

        ledger["publication"] = pub;

        const auto next = hash(head + ledger.dump()).substr(0, 40);
        nextRefs[snapshot] = next;
        ledgers.emplace(next, std::move(ledger));
        refs.swap(nextRefs);
        head = next;

        sim.event("publication", {{"publication", pub}, {"head", head}, {"receipts", ledgers.at(head).at("receipts")}});
    }

} // namespace githubsim
