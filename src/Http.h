#pragma once
#include "Repository.h"

#include <auth/Security.h>
#include <express/Request.h>
#include <express/Response.h>
#include <functional>
#include <map>
#include <openssl/evp.h>

namespace githubsim {
    using Req = std::shared_ptr<express::Request>;
    using Res = std::shared_ptr<express::Response>;
    using Fields = std::map<std::string, std::string>;
    using Key = std::shared_ptr<EVP_PKEY>;
    using snodec::auth::epochSeconds;
    using snodec::auth::require;
    using snodec::auth::urlEncode;

    struct Reply {
        int code{};
        std::string body, stamp, signature;
    };

    using Receive = std::function<void(const Reply&)>;
    std::string hash(const std::string& data);
    std::string mac(const std::string& secret, const std::string& data);
    std::string encode(const Fields& fields);
    Fields decode(const std::string& form);
    Key readKey(const std::string& path);
    std::string signToken(const Json& header, const Json& claims, const Key& key);
    Json verifyToken(const std::string& token, const Key& key);
    void answer(const Res& res, int status, const Json& data);

} // namespace githubsim
