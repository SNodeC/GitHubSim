#include "Http.h"

#include <openssl/hmac.h>
#include <openssl/pem.h>
#include <sstream>

namespace githubsim {
    namespace {
        std::string hex(const unsigned char* bytes, size_t size) {
            constexpr char digits[] = "0123456789abcdef";
            std::string result;

            for (size_t i = 0; i < size; ++i) {
                result += digits[bytes[i] >> 4];
                result += digits[bytes[i] & 15];
            }

            return result;
        }

        std::string unescape(const std::string& input) {
            std::string result;

            for (size_t i = 0; i < input.size(); ++i) {
                if (input[i] == '%') {
                    require(i + 2 < input.size() && std::isxdigit(static_cast<unsigned char>(input[i + 1])) != 0 &&
                                std::isxdigit(static_cast<unsigned char>(input[i + 2])) != 0,
                            "invalid form");
                    result += static_cast<char>(std::stoi(input.substr(i + 1, 2), nullptr, 16));
                    i += 2;
                } else {
                    result += input[i] == '+' ? ' ' : input[i];
                }
            }

            return result;
        }
    } // namespace

    std::string hash(const std::string& data) {
        unsigned char digest[32];
        SHA256(reinterpret_cast<const unsigned char*>(data.data()), data.size(), digest);

        return hex(digest, 32);
    }

    std::string mac(const std::string& secret, const std::string& data) {
        unsigned char digest[EVP_MAX_MD_SIZE];
        unsigned len = 0;
        require(HMAC(EVP_sha256(),
                     secret.data(),
                     secret.size(),
                     reinterpret_cast<const unsigned char*>(data.data()),
                     data.size(),
                     digest,
                     &len) != nullptr,
                "HMAC failed");

        return "sha256=" + hex(digest, len);
    }

    std::string encode(const Fields& fields) {
        std::string output;

        for (const auto& [key, value] : fields) {
            if (!output.empty()) {
                output += '&';
            }
            output += urlEncode(key) + "=" + urlEncode(value);
        }

        return output;
    }

    Fields decode(const std::string& form) {
        Fields fields;
        std::stringstream input(form);
        std::string part;

        while (std::getline(input, part, '&')) {
            auto split = part.find('=');
            require(split != std::string::npos, "invalid form");
            fields.emplace(unescape(part.substr(0, split)), unescape(part.substr(split + 1)));
        }

        return fields;
    }

    Key readKey(const std::string& path) {
        const std::unique_ptr<BIO, decltype(&BIO_free)> file(BIO_new_file(path.c_str(), "r"), BIO_free);
        Key key(file ? PEM_read_bio_PrivateKey(file.get(), nullptr, nullptr, nullptr) : nullptr, EVP_PKEY_free);
        require(key && EVP_PKEY_is_a(key.get(), "RSA") == 1, "expected test RSA key");

        return key;
    }

    std::string signToken(const Json& header, const Json& claims, const Key& key) {
        using snodec::auth::base64Url;
        auto msg = base64Url(header.dump()) + "." + base64Url(claims.dump());

        const std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
        require(EVP_DigestSignInit(ctx.get(), nullptr, EVP_sha256(), nullptr, key.get()) == 1, "sign init");

        size_t size = EVP_PKEY_get_size(key.get());
        std::string sig(size, 0);
        require(EVP_DigestSign(ctx.get(),
                               reinterpret_cast<unsigned char*>(sig.data()),
                               &size,
                               reinterpret_cast<const unsigned char*>(msg.data()),
                               msg.size()) == 1,
                "sign failed");
        sig.resize(size);

        return msg + "." + base64Url(sig);
    }

    Json verifyToken(const std::string& token, const Key& key) {
        using snodec::auth::decodeBase64Url;
        const auto first = token.find('.');
        const auto last = token.rfind('.');
        require(first < last && Json::parse(decodeBase64Url(token.substr(0, first))).at("alg") == "RS256", "invalid token");
        const auto sig = decodeBase64Url(token.substr(last + 1));

        const std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
        require(EVP_DigestVerifyInit(ctx.get(), nullptr, EVP_sha256(), nullptr, key.get()) == 1 &&
                    EVP_DigestVerify(ctx.get(),
                                     reinterpret_cast<const unsigned char*>(sig.data()),
                                     sig.size(),
                                     reinterpret_cast<const unsigned char*>(token.data()),
                                     last) == 1,
                "invalid signature");
        auto claims = Json::parse(decodeBase64Url(token.substr(first + 1, last - first - 1)));
        require(claims.at("exp").get<int64_t>() > epochSeconds(), "expired token");

        return claims;
    }

    void answer(const Res& res, int status, const Json& data) {
        res->status(status).set("Content-Type", "application/json").send(data.dump());
    }

} // namespace githubsim
