// 临时自检：直接用固定 SIG/DIFF 调 solvePowChallenge，检查返回的 nonce 是否真的满足条件。
// 用法: tvbox_sha_prefix_probe <sig> <diff> [expect_first_match_hex]
#include <cstdio>
#include <string>

#include "http/pow_challenge.h"
#include "utils/crypto_utils.h"

static std::string hexDigest(const std::string& text) {
    unsigned char digest[32] = {};
    tvbox::crypto::Sha256Prefix state{std::string_view()};
    state.digest(std::string_view(text), digest);
    std::string out;
    char buffer[3] = {};
    for (int i = 0; i < 32; ++i) {
        std::snprintf(buffer, sizeof buffer, "%02x", digest[i]);
        out += buffer;
    }
    return out;
}

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <sig> <diff> [expected_first_match_hex]\n", argv[0]);
        return 2;
    }
    const std::string sig = argv[1];
    const std::string diff = argv[2];
    tvbox::http::PowChallenge challenge;
    challenge.sig = sig;
    challenge.diff = diff;
    unsigned long long nonce = 0;
    if (!tvbox::http::solvePowChallenge(challenge, 0, nonce)) {
        std::fprintf(stderr, "solve failed\n");
        return 1;
    }
    const std::string digest = hexDigest(sig + std::to_string(nonce));
    const bool matches = digest.compare(0, diff.size(), diff) == 0;
    std::printf("nonce=%llu digest=%s match=%s\n", nonce, digest.c_str(), matches ? "yes" : "NO");
    if (argc > 3) {
        if (std::string(argv[3]) != digest) {
            std::fprintf(stderr, "digest mismatch\nexpected=%s\nactual  =%s\n", argv[3], digest.c_str());
            return 1;
        }
        std::printf("digest ok\n");
    }
    return matches ? 0 : 1;
}