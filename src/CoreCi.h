#pragma once
#include "Simulator.h"

namespace githubsim {
    class CoreCi {
    public:
        CoreCi(Simulator& sim, const std::filesystem::path& root, unsigned port, std::string ca, std::string secret);

        void routes(express::Router& router, const std::string& origin, const Key& key);
        void phase(Run& run, Finished done);

    private:
        Simulator& sim;
        unsigned port;
        std::string ca;
        std::string secret;
        std::string head = std::string(40, '0');
        std::map<std::string, std::string> refs{{"refs/snapshots/feed/pre-x", head}};
        std::map<std::string, Json> ledgers{{head, Json::array()}};
        std::map<uint64_t, Json> documents, artifacts;
        std::map<std::string, Fields> codes, refresh;
        static bool publishing(const Run& run);
        static std::string identity(const Run& run);
        static std::string base(const Run& run);
        static Fields owner(const Run& run);
        static Json artifact(const Json& document);

        void request(const std::string& path, const Fields& fields, Receive receive) const;
        void claim(Run& run, const std::string& path, const Fields& fields, Finished done);
        void report(Run& run, Fields fields, Finished done);
        void publish(const Json& plan);
        void reportReceipts(Run& run, const std::string& commit, size_t index, Finished done);
        void oauth(express::Router& router, const std::string& origin, const Key& key);
    };

} // namespace githubsim
