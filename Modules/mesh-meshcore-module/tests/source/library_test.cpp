#include "doctest.h"

#include <AES.h>
#include <Mesh.h>
#include <SHA256.h>

#include "test_node.h"

#include <cstring>
#include <deque>
#include <random>
#include <string>
#include <vector>

namespace {

// region Two MeshCore nodes on a shared channel without loss

/** A transmission arrives at the peer right away */
class TestRadio final : public mesh::Radio {
    bool sending = false;

public:
    TestRadio* peer = nullptr;
    std::deque<std::vector<uint8_t>> inbox;

    int recvRaw(uint8_t* bytes, int size) override {
        if (inbox.empty()) {
            return 0;
        }
        const int length = std::min(static_cast<int>(inbox.front().size()), size);
        memcpy(bytes, inbox.front().data(), length);
        inbox.pop_front();
        return length;
    }
    uint32_t getEstAirtimeFor(int) override { return 10; }
    float packetScore(float, int) override { return 1.0f; }
    bool startSendRaw(const uint8_t* bytes, int length) override {
        peer->inbox.emplace_back(bytes, bytes + length);
        sending = true;
        return true;
    }
    bool isSendComplete() override { return sending; }
    void onSendFinished() override { sending = false; }
    bool isInRecvMode() const override { return !sending; }
};

struct Network {
    TestClock clock;
    TestRandom random;
    TestTime time;
    TestRadio radioA;
    TestRadio radioB;
    StaticPoolPacketManager packetsA { 8 };
    StaticPoolPacketManager packetsB { 8 };
    SimpleMeshTables tablesA;
    SimpleMeshTables tablesB;
    TestNode a { radioA, clock, random, time, packetsA, tablesA };
    TestNode b { radioB, clock, random, time, packetsB, tablesB };

    Network() {
        radioA.peer = &radioB;
        radioB.peer = &radioA;
        a.begin();
        b.begin();
    }

    void run() {
        for (int i = 0; i < 20; i++) {
            clock.now += 100;
            a.loop();
            b.loop();
        }
    }
};

// endregion

} // namespace

TEST_CASE("AES-128 of the MeshCore library matches the FIPS-197 test vector") {
    const uint8_t key[16] = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f };
    const uint8_t plaintext[16] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff };
    const uint8_t expected[16] = { 0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30, 0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a };
    AES128 aes;
    REQUIRE(aes.setKey(key, sizeof(key)));
    uint8_t ciphertext[16];
    aes.encryptBlock(ciphertext, plaintext);
    CHECK_EQ(memcmp(ciphertext, expected, sizeof(expected)), 0);
    uint8_t decrypted[16];
    aes.decryptBlock(decrypted, ciphertext);
    CHECK_EQ(memcmp(decrypted, plaintext, sizeof(plaintext)), 0);
}

TEST_CASE("SHA-256 and HMAC-SHA256 of the MeshCore library match the test vectors") {
    const uint8_t abc[32] = {
        0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
        0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad,
    };
    SHA256 sha;
    sha.update("a", 1);
    sha.update("bc", 2);
    uint8_t hash[32];
    sha.finalize(hash, sizeof(hash));
    CHECK_EQ(memcmp(hash, abc, sizeof(abc)), 0);

    // RFC 4231 test case 2, truncated like MeshCore's MAC
    SHA256 hmac;
    hmac.resetHMAC("Jefe", 4);
    const char* message = "what do ya want for nothing?";
    hmac.update(message, strlen(message));
    uint8_t mac[2];
    hmac.finalizeHMAC("Jefe", 4, mac, sizeof(mac));
    CHECK_EQ(mac[0], 0x5b);
    CHECK_EQ(mac[1], 0xdc);
}

TEST_CASE("MeshCore library nodes verify adverts and decrypt direct messages") {
    Network network;
    network.a.peer = network.b.self_id;
    network.b.peer = network.a.self_id;

    network.a.sendSelfAdvert("a");
    network.run();
    REQUIRE_EQ(network.b.adverts.size(), 1u);
    CHECK(network.b.adverts[0].matches(network.a.self_id));

    network.a.sendText("hello mesh");
    network.run();
    REQUIRE_EQ(network.b.texts.size(), 1u);
    CHECK_EQ(network.b.texts[0], "hello mesh");
    CHECK_EQ(network.a.acks.size(), 1u);

    // A message for a node with another key isn't read
    network.b.peer = mesh::LocalIdentity(&network.random);
    network.a.sendText("not for you");
    network.run();
    CHECK_EQ(network.b.texts.size(), 1u);
}
