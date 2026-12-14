#include <string.h>

#include "tvbox_core.h"

static int check_sha256_batch(void) {
    static const char hex[] = "0123456789abcdef";
    static const char binary[] = {'a', '\0', 'b'};
    static const char* const expected[] = {
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
        "59b271ae1bbcb1d31d41929817f4b16fb439eb4f31520b5ad1d5ce98920a7138",
    };
    const tvbox_byte_span inputs[] = {{"abc", 3}, {NULL, 0}, {binary, sizeof(binary)}};
    const tvbox_byte_span invalid = {NULL, 1};
    unsigned char serial[3][TVBOX_SHA256_DIGEST_SIZE];
    unsigned char parallel[3][TVBOX_SHA256_DIGEST_SIZE];

    if (tvbox_sha256_batch(inputs, 3, &serial[0][0], sizeof(serial), 1) != 0 ||
        tvbox_sha256_batch(inputs, 3, &parallel[0][0], sizeof(parallel), 8) != 0 ||
        memcmp(serial, parallel, sizeof(serial)) != 0) return 1;

    for (size_t input = 0; input < 3; ++input) {
        for (size_t byte = 0; byte < TVBOX_SHA256_DIGEST_SIZE; ++byte) {
            unsigned char value = serial[input][byte];
            if (hex[value >> 4] != expected[input][2 * byte] ||
                hex[value & 15] != expected[input][2 * byte + 1]) return 1;
        }
    }

    return tvbox_sha256_batch(NULL, 0, NULL, 0, 1) != 0 ||
           tvbox_sha256_batch(inputs, 3, &serial[0][0], sizeof(serial) - 1, 1) != -1 ||
           tvbox_sha256_batch(inputs, 3, &serial[0][0], sizeof(serial), 0) != -1 ||
           tvbox_sha256_batch(&invalid, 1, &serial[0][0], sizeof(serial), 1) != -1;
}

static int check_pow(void) {
    static const unsigned char target[TVBOX_POW_DIGEST_SIZE] = {
        0xd7, 0x0c, 0xd6, 0x1b, 0xd7, 0x38, 0x7a, 0xe5,
        0xf5, 0xbd, 0x92, 0x43, 0x49, 0xc6, 0xe1, 0xb6,
        0x01, 0xa2, 0x8e, 0xfc, 0x88, 0x91, 0x55, 0x41,
        0xe8, 0x18, 0x7f, 0xe0, 0x33, 0xc6, 0x50, 0x52
    };
    unsigned long long nonce = 0;
    if (tvbox_pow_solve("tvbox-pow-", target, sizeof(target), 0, 1000, 8, &nonce) != 0 ||
        nonce != 0) return 1;
    if (tvbox_pow_solve("tvbox-pow-", target, sizeof(target), 1, 1000, 8, &nonce) != 1) return 2;
    return tvbox_pow_solve("tvbox-pow-", target, sizeof(target), 0, 1000, 0, &nonce) != -1;
}

int main(void) {
    if (strcmp(tvbox_version(), TVBOX_CORE_VERSION) != 0 ||
        tvbox_api_version() != TVBOX_CORE_API_VERSION) return 1;
    if (check_sha256_batch() != 0) return 3;
    if (check_pow() != 0) return 4;

    void* engine = tvbox_create();
    if (engine == NULL) return 2;

    const char* keys = tvbox_source_keys(engine);
    int status = keys == NULL || keys[0] != '\0';
    if (tvbox_home_content(engine, "missing", 1) != NULL) status = 1;
    const char* error = tvbox_last_error(engine);
    if (error == NULL || error[0] == '\0') status = 1;
    if (tvbox_get_search_concurrency(engine) != TVBOX_DEFAULT_SEARCH_CONCURRENCY ||
        tvbox_set_search_concurrency(engine, 0) == 0 ||
        tvbox_set_search_concurrency(engine, 21) == 0 ||
        tvbox_get_search_concurrency(engine) != TVBOX_DEFAULT_SEARCH_CONCURRENCY) status = 1;
    if (tvbox_home_batch(engine, "[\"\"]", 1) != NULL || tvbox_last_error(engine)[0] == '\0') status = 1;
    const char* homes = tvbox_home_batch(engine, "[]", 1);
    if (homes == NULL || strcmp(homes, "[]") != 0 || tvbox_last_error(engine)[0] != '\0') status = 1;
    tvbox_proxy_response proxy = {200, "text/plain", "{}", NULL, 1};
    if (tvbox_proxy(engine, "missing", NULL, &proxy) == 0 ||
        proxy.status_code || proxy.content_type || proxy.headers_json || proxy.body ||
        proxy.body_size) status = 1;
    if (tvbox_playback_proxy(engine, "missing", "{}", &proxy) == 0 ||
        tvbox_last_error(engine)[0] == '\0') status = 1;
    if (tvbox_source_keys(engine) == NULL || tvbox_last_error(engine)[0] != '\0') status = 1;
    tvbox_destroy(engine);
    return status;
}
