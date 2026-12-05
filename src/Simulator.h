#pragma once
#include "Http.h"

#include <deque>
#include <express/Router.h>
#include <fstream>
#include <random>

namespace githubsim {
    struct Run {
        uint64_t id;
        const Repository& repository;
        const Workflow& workflow;
        std::string file, branch, title, status = "queued", conclusion;
        Json inputs;
        std::vector<std::string> labels;
        size_t phase = 0;
        unsigned attempt = 1;
        time_t created = epochSeconds();
        Json api() const;
    };

    struct Timing {
        double delayMin, delayMax, jobMin, jobMax, fail;
        bool deterministic;
        unsigned seed;
        double labelJitter;
        double sample(const Run& run, const std::string& purpose) const;
        double milliseconds(const Run& run) const;
        bool fails(const Run& run) const;
        std::vector<std::pair<std::string, double>> durations, scales, failures;
    };

    using Finished = std::function<void(std::string)>;

    class Simulator {
    public:
        Simulator(Timing config, std::string origin, const std::string& path);
        const Repository& loadRepository(const std::filesystem::path& directory,
                                         const std::string& fullName,
                                         const std::vector<std::string>& paths,
                                         const std::string& revision = {});
        void middleware(express::Router& router);
        void routes(express::Router& router,
                    const Key& key,
                    const std::string& appId,
                    const std::string& installationId,
                    std::function<void(Run&, Finished)> phase,
                    std::function<void(const Run&)> completed);
        bool fails(const Run& run) const;
        void event(std::string name, Json facts = {});

    private:
        Timing timing;
        std::mt19937 random;
        std::string origin;
        std::ofstream log;
        std::map<std::string, Repository> repos;
        std::map<uint64_t, std::deque<Run>> runs;
        std::function<void(Run&, Finished)> onPhase;
        std::function<void(const Run&)> onCompleted;
        std::map<std::string, int64_t> tokens;
        void advance(Run& run);
        void finish(Run& run, const std::string& conclusion);
        const Repository& repo(const Req& req) const;
        Run& findRun(const Req& req);
        void page(const Req& req, const Res& res, const Json& rows, const std::string& field) const;
    };

} // namespace githubsim
