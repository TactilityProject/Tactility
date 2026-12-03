#pragma once

#include <Mesh.h>
#include <helpers/AdvertDataHelpers.h>
#include <helpers/SimpleMeshTables.h>
#include <helpers/StaticPoolPacketManager.h>

#include <cstring>
#include <random>
#include <string>
#include <vector>

// A MeshCore node of the MeshCore library, which plays the other node in tests

class TestClock final : public mesh::MillisecondClock {
public:
    unsigned long now = 1000;
    unsigned long getMillis() override { return now; }
};

class TestRandom final : public mesh::RNG {
    std::mt19937 generator { 42 };

public:
    void random(uint8_t* destination, size_t size) override {
        for (size_t i = 0; i < size; i++) {
            destination[i] = static_cast<uint8_t>(generator());
        }
    }
};

class TestTime final : public mesh::RTCClock {
public:
    uint32_t getCurrentTime() override { return 1750000000; }
    void setCurrentTime(uint32_t) override {}
};

class TestNode final : public mesh::Mesh {
    TestTime& time;

protected:
    int searchPeersByHash(const uint8_t* hash) override { return peer.pub_key[0] == hash[0] ? 1 : 0; }

    void getPeerSharedSecret(uint8_t* secret, int) override { self_id.calcSharedSecret(secret, peer); }

    void onPeerDataRecv(mesh::Packet*, uint8_t type, int, const uint8_t*, uint8_t* data, size_t length) override {
        if (type == PAYLOAD_TYPE_TXT_MSG && length > 5) {
            data[length] = 0;
            const char* text = reinterpret_cast<const char*>(data + 5);
            texts.emplace_back(text);
            // The hash of the timestamp, flags and text with the sender's key acknowledges the message
            uint32_t ack;
            mesh::Utils::sha256(reinterpret_cast<uint8_t*>(&ack), 4, data, 5 + strlen(text), peer.pub_key, PUB_KEY_SIZE);
            sendFlood(createAck(ack));
        }
    }

    void onAckRecv(mesh::Packet*, uint32_t ack) override { acks.push_back(ack); }

    bool onPeerPathRecv(mesh::Packet*, int, const uint8_t*, uint8_t*, uint8_t, uint8_t extraType, uint8_t* extra, uint8_t extraLength) override {
        paths++;
        if (extraType == PAYLOAD_TYPE_ACK && extraLength >= 4) {
            uint32_t ack;
            memcpy(&ack, extra, 4);
            acks.push_back(ack);
        }
        return false;
    }

    void onAdvertRecv(mesh::Packet*, const mesh::Identity& identity, uint32_t, const uint8_t*, size_t) override {
        adverts.push_back(identity);
    }

public:
    mesh::Identity peer;
    std::vector<std::string> texts;
    std::vector<mesh::Identity> adverts;
    std::vector<uint32_t> acks;
    int paths = 0;

    TestNode(mesh::Radio& radio, mesh::MillisecondClock& clock, TestRandom& random, TestTime& time, StaticPoolPacketManager& packets, SimpleMeshTables& tables) :
        mesh::Mesh(radio, clock, random, time, packets, tables), time(time) {
        self_id = mesh::LocalIdentity(&random);
    }

    void sendText(const char* text) {
        uint8_t data[5 + 64] = {};
        const uint32_t timestamp = time.getCurrentTime();
        memcpy(data, &timestamp, 4);
        const size_t length = strlen(text);
        memcpy(data + 5, text, length);
        uint8_t secret[PUB_KEY_SIZE];
        self_id.calcSharedSecret(secret, peer);
        sendFlood(createDatagram(PAYLOAD_TYPE_TXT_MSG, peer, secret, data, 5 + length));
    }

    void sendSelfAdvert(const char* name) {
        uint8_t appData[MAX_ADVERT_DATA_SIZE];
        const uint8_t length = AdvertDataBuilder(ADV_TYPE_CHAT, name).encodeTo(appData);
        sendFlood(createAdvert(self_id, appData, length));
    }
};

