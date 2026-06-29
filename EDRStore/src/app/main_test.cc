/**
 * @file main_test.cc
 * @brief focused tests for ECB-only chunk encryption
 */

#include "../../include/client/two_phase_enc.h"

using namespace std;

namespace {
    void Require(bool condition, const string& message) {
        if (!condition) {
            cerr << "FAIL: " << message << endl;
            exit(EXIT_FAILURE);
        }
    }

    vector<uint8_t> MakeData(uint32_t size) {
        vector<uint8_t> data(size);
        uint32_t state = size + 17;
        for (uint32_t i = 0; i < size; i++) {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            data[i] = static_cast<uint8_t>(state & 0xff);
        }
        return data;
    }
}

int main() {
    array<uint8_t, CHUNK_HASH_SIZE> key;
    for (size_t i = 0; i < key.size(); i++) {
        key[i] = static_cast<uint8_t>(i + 1);
    }

    const vector<uint32_t> test_sizes = {
        1, 15, 16, 17, 4096, 8192, 16384
    };
    TwoPhaseEnc encryptor;
    for (uint32_t size : test_sizes) {
        vector<uint8_t> input = MakeData(size);
        vector<uint8_t> first_cipher(ENC_MAX_CHUNK_SIZE);
        vector<uint8_t> second_cipher(ENC_MAX_CHUNK_SIZE);
        vector<uint8_t> restored(ENC_MAX_CHUNK_SIZE);

        uint32_t first_size = encryptor.TwoPhaseEncChunk(input.data(), size,
            key.data(), first_cipher.data());
        uint32_t second_size = encryptor.TwoPhaseEncChunk(input.data(), size,
            key.data(), second_cipher.data());
        uint32_t expected_size = (size / CRYPTO_BLOCK_SIZE + 1) *
            CRYPTO_BLOCK_SIZE;

        Require(first_size == expected_size,
            "unexpected ECB padding size for input " + to_string(size));
        Require(second_size == first_size &&
            memcmp(first_cipher.data(), second_cipher.data(), first_size) == 0,
            "ECB encryption is not deterministic for input " +
            to_string(size));

        uint32_t restored_size = encryptor.TwoPhaseDecChunk(
            first_cipher.data(), first_size, key.data(), restored.data());
        Require(restored_size == size,
            "ECB round-trip size mismatch for input " + to_string(size));
        Require(memcmp(input.data(), restored.data(), size) == 0,
            "ECB round-trip data mismatch for input " + to_string(size));
    }

    cout << "ECB-only encryption tests passed" << endl;
    return EXIT_SUCCESS;
}
