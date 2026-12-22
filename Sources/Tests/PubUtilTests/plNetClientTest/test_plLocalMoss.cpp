#include <gtest/gtest.h>
#include <chrono>
#include <cstdlib>
#include <thread>

#include "plFileSystem.h"
#include "pfConsoleCore/pfServerIni.h"
#include "plNetClientComm/plNetClientComm.h"
#include "plNetGameLib/plNetGameLib.h"

extern bool gDataServerLocal;

// Run in a separate process: applying server.ini changes global client settings.
TEST(LocalMoss, DISABLED_OnlineAuthRoundTrip)
{
    const char* path = std::getenv("PLASMA_MOSS_SERVER_INI");
    ASSERT_NE(nullptr, path);
    pfServerIni config;
    config.Parse(plFileName(path));
    ASSERT_EQ(ST_LITERAL("127.0.0.1"), config.fAuthHostname);
    config.Apply();
    NetCommSetOfflineMode(false);
    ASSERT_FALSE(NetCommIsOffline());
    gDataServerLocal = true;
    NetCommStartup();
    NetCliAuthAutoReconnectEnable(false);
    NetCommConnect();

    using namespace std::chrono;
    auto deadline = steady_clock::now() + seconds(12);
    bool sent = false, received = false;
    // MOSS implements the fixed-size keepalive without optional payload data.
    while (!received && steady_clock::now() < deadline) {
        NetCommUpdate();
        if (!sent && NetCliAuthQueryConnected()) {
            sent = true;
            NetCliAuthPingRequest(1, 0, "",
                [&](ENetError result, unsigned, unsigned, unsigned size, const uint8_t*) {
                    received = true;
                    EXPECT_EQ(kNetSuccess, result);
                    EXPECT_EQ(0u, size);
                });
        }
        std::this_thread::sleep_for(milliseconds(10));
    }
    EXPECT_TRUE(sent);
    EXPECT_TRUE(received);
    NetCommShutdown();
}
