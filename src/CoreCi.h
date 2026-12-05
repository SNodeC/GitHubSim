#pragma once
#include "Simulator.h"

#include <set>

namespace githubsim {
    class CoreCi {
    public:
        CoreCi(Simulator& sim, const std::filesystem::path& root, unsigned port, std::string ca, std::string secret, std::string failure);

        void routes(express::Router& router, const std::string& origin, const Key& key);
        void phase(Run& run, Finished done);
        void completed(const std::string& webhook, const Run& run);

    private:
        Simulator& sim;
        unsigned port;
        std::string ca;
        std::string secret, failure;
        std::string head = std::string(40, '0');
        std::map<std::string, std::string> refs{{"pre-x", head}};
        std::map<std::string, Json> ledgers{{head, Json::object()}};
        std::set<std::string> unavailable;
        std::map<uint64_t, Json> documents, artifacts;
        std::map<std::string, Fields> codes, refresh;

        static std::string identity(const Run& run);
        static std::string base(const Run& run);
        static Fields owner(const Run& run);
        static Json artifact(const Run& run, const Json& input);

        void request(const std::string& path, const Fields& fields, Receive receive) const;
        void post(const std::string& path, const std::string& body, const Fields& headers, Receive receive, unsigned retry = 0) const;
        void claim(Run& run, const std::string& path, const Fields& fields, Finished done);
        void report(Run& run, Fields fields, Finished done);
        Fields publish(const Run& run, const Json& plan);
        void oauth(express::Router& router, const std::string& origin, const Key& key);
    };

} // namespace githubsim
