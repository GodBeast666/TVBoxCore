// RSW（x^(2^t) mod N）求解自检：与外部（Python）算出的期望值比对。
// 用法: tvbox_pow_rsw_probe <N_hex> <x_hex> <t> [expected_y_hex]
#include <cstdio>
#include <cstdlib>
#include <string>

#include "http/pow_rsw.h"

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "usage: %s <N_hex> <x_hex> <t> [expected_y_hex]\n", argv[0]);
        return 2;
    }
    tvbox::http::RswChallenge challenge;
    challenge.n_hex = argv[1];
    challenge.x_hex = argv[2];
    challenge.iterations = std::strtoull(argv[3], nullptr, 10);
    std::string y;
    if (!tvbox::http::solveRswChallenge(challenge, y)) {
        std::fprintf(stderr, "solve failed\n");
        return 1;
    }
    std::printf("%s\n", y.c_str());
    if (argc > 4) {
        if (std::string(argv[4]) != y) {
            std::fprintf(stderr, "mismatch\nexpected=%s\nactual  =%s\n", argv[4], y.c_str());
            return 1;
        }
        std::printf("match\n");
    }
    return 0;
}