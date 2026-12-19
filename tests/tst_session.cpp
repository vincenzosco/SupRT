// Sup's tst_session (sup/tests/tst_session.cpp) on googletest: what a
// disconnect code means, the backoff, the heartbeat, pairing helpers.

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

#include <gtest/gtest.h>

#include "testutil.h"

#include "binary/node.h"

#include "chat/taskgate.h"
#include "config.h"
#include "session/heartbeat.h"
#include "session/policy.h"

using namespace sup::session;

// Each heartbeat pings; a server silent for two whole windows is gone.
TEST(Session, beatPingsUnlessSilent)
{
    ASSERT_EQ(int(onBeat(std::chrono::seconds(10), 60)), int(Beat::Ping));
    ASSERT_EQ(int(onBeat(std::chrono::seconds(119), 60)), int(Beat::Ping));
    ASSERT_EQ(int(onBeat(std::chrono::seconds(121), 60)), int(Beat::Reconnect));
}

// A beat lands in its window (the kernel may move it inside); cancel() ends a
// wait at once.
TEST(Session, heartbeatWaitsAndCancels)
{
    std::unique_ptr<Heartbeat> hb = makeHeartbeat();
    auto elapsed = [start = std::chrono::steady_clock::now()]() mutable {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    };
    ASSERT_TRUE(hb->wait(1, 2));
    ASSERT_TRUE(elapsed() >= 900 && elapsed() < 2500);

    std::atomic<bool> result(true);
    std::thread th([&] { result = hb->wait(30, 60); });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const auto cancelled = std::chrono::steady_clock::now();
    hb->cancel();
    th.join();
    ASSERT_TRUE(!result);
    ASSERT_TRUE(std::chrono::steady_clock::now() - cancelled < std::chrono::milliseconds(1000));
    // Cancelled for good: the next wait does not sleep at all.
    const auto again = std::chrono::steady_clock::now();
    ASSERT_FALSE(hb->wait(30, 60));
    ASSERT_TRUE(std::chrono::steady_clock::now() - again < std::chrono::milliseconds(500));
}

TEST(Session, backoffGrowsAndCaps)
{
    ASSERT_EQ(backoffMs(0), 0);
    ASSERT_EQ(backoffMs(1), 1000);
    ASSERT_EQ(backoffMs(2), 2000);
    ASSERT_EQ(backoffMs(3), 4000);
    ASSERT_EQ(backoffMs(6), 32000);
    ASSERT_EQ(backoffMs(7), 60000);
    ASSERT_EQ(backoffMs(100), 60000);
}

TEST(Session, sessionGoneWipes)
{
    const int reasons[] = {401, 403, 411, 419};
    for (int r : reasons) {
        const Decision d = decide(r, true, 0);
        ASSERT_EQ(int(d.kind), int(Decision::Wipe));
        ASSERT_TRUE(!d.error.empty());
    }
}

TEST(Session, replacedStops)
{
    const Decision d = decide(440, true, 0);
    ASSERT_EQ(int(d.kind), int(Decision::Stop));
    ASSERT_TRUE(!d.error.empty());
}

TEST(Session, restartAfterPairingIsImmediate)
{
    const Decision d = decide(515, true, 5);
    ASSERT_EQ(int(d.kind), int(Decision::Reconnect));
    ASSERT_EQ(d.delayMs, 0);
}

TEST(Session, versionRejectedRefetches)
{
    const Decision d = decide(405, true, 0);
    ASSERT_EQ(int(d.kind), int(Decision::Reconnect));
    ASSERT_TRUE(d.refetchVersion);
    ASSERT_EQ(d.delayMs, 1000);
}

// A dropped connection of a paired session backs off; an unpaired one (the
// QR expired) waits for the user instead of rotating QRs forever.
TEST(Session, lostConnection)
{
    Decision d = decide(428, true, 2);
    ASSERT_EQ(int(d.kind), int(Decision::Reconnect));
    ASSERT_EQ(d.delayMs, 4000);
    ASSERT_TRUE(d.error.empty());

    d = decide(408, false, 0);
    ASSERT_EQ(int(d.kind), int(Decision::Stop));
}

// A browser companion that still asks for the full history (requireFullSync)
// and takes every chunk.
TEST(Session, asksForFullHistory)
{
    wa::auth::Config cfg;
    clientIdentity(cfg);
    ASSERT_TRUE(cfg.syncFullHistory);
    ASSERT_EQ(cfg.browser[1], std::string("Chrome"));  // a browser, not a desktop app
    ASSERT_TRUE(bool(cfg.shouldSyncHistoryMessage));
    proto::Message_HistorySyncNotification full;
    full.set_synctype(proto::Message_HistorySyncType_FULL);
    ASSERT_TRUE(cfg.shouldSyncHistoryMessage(full));  // baileys' default skips FULL
}

// The server's clock from <success t="seconds">: our sends are stamped with it,
// so a phone whose clock runs behind does not sort its messages above replies.
TEST(Session, serverClockOffset)
{
    wa::binary::BinaryNode n;
    n.tag = "success";
    n.attrs["t"] = "1790509726";
    ASSERT_EQ(*serverOffsetMs(n, 1790509688000), int64_t(38000));  // device 38 s behind
    wa::binary::BinaryNode none;
    none.tag = "success";
    ASSERT_TRUE(!serverOffsetMs(none, 1).has_value());
}

TEST(Session, pairingHelpers)
{
    ASSERT_EQ(phoneDigits("+7 (900) 123-45-67"), std::string("79001234567"));
    ASSERT_EQ(formatPairingCode("ABCD1234"), std::string("ABCD-1234"));
    ASSERT_EQ(formatPairingCode("odd"), std::string("odd"));
}


// The WA Web version kept between starts: it round-trips, a week is its life, and a
// damaged or foreign file is no version.
TEST(Session, savedVersion)
{
    const SavedVersion v{{2, 3000, 1043857760}, 1766000000};
    const std::string text = formatSavedVersion(v);
    ASSERT_EQ(text, std::string("2 3000 1043857760 1766000000"));
    const std::optional<SavedVersion> back = parseSavedVersion(text + "\n");
    ASSERT_TRUE(back.has_value());
    ASSERT_EQ(back->version[2], 1043857760);
    ASSERT_EQ(back->savedAt, int64_t(1766000000));

    ASSERT_TRUE(savedVersionFresh(v, v.savedAt + kVersionMaxAgeSec - 1));
    ASSERT_TRUE(!savedVersionFresh(v, v.savedAt + kVersionMaxAgeSec));
    ASSERT_TRUE(!savedVersionFresh(v, v.savedAt - 1));  // the clock went back

    for (const char *bad : {"", "garbage", "2 3000 1043857760", "0 0 0 0", "2 3000 -5 1766000000", "999 3000 1 1"})
        ASSERT_TRUE(!parseSavedVersion(bad).has_value());
}

// The notes of the jobs after a connection: the same open question is not asked again for a
// day; a changed one, a stale note or a clock set back is.
TEST(Session, taskGate)
{
    using namespace sup::chat;
    const std::string a = taskSignature({"x@s.whatsapp.net", "y@s.whatsapp.net"});
    ASSERT_EQ(a, taskSignature({"y@s.whatsapp.net", "x@s.whatsapp.net"}));  // order does not matter
    ASSERT_TRUE(a != taskSignature({"x@s.whatsapp.net"}));
    ASSERT_TRUE(taskSignature({"ab", "c"}) != taskSignature({"a", "bc"}));
    ASSERT_EQ(taskSignature({}).substr(0, 2), std::string("0:"));

    const int64_t day = 24 * 3600 * 1000;
    TaskNote n;
    n.at = 1000000;
    n.sig = a;
    ASSERT_TRUE(!taskDue(n, a, n.at + 1000, day));
    ASSERT_TRUE(taskDue(n, a, n.at + day, day));                        // old
    ASSERT_TRUE(taskDue(n, taskSignature({"z@s.whatsapp.net"}), n.at + 1000, day));  // changed
    ASSERT_TRUE(taskDue(n, a, n.at - 1, day));                           // clock back
    ASSERT_TRUE(taskDue(TaskNote(), a, 5, day));                         // never asked

    const TaskNote back = parseTaskNote(formatTaskNote(n));
    ASSERT_EQ(back.at, n.at);
    ASSERT_EQ(back.sig, n.sig);
    ASSERT_EQ(parseTaskNote("junk").at, int64_t(0));
    ASSERT_EQ(parseTaskNote("12x 0:0").at, int64_t(0));
}
