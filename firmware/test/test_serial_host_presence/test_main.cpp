// Native unit tests for the native USB link debounce
// (transport/serial/host_presence.h): a momentary start-of-frame gap keeps
// the serial host session, a sustained one ends it.

#include <unity.h>

#include <cstdint>

#include "transport/serial/host_presence.h"

using landlink::transport::serial_link::presence::Event;
using landlink::transport::serial_link::presence::HostPresence;
using landlink::transport::serial_link::presence::kGoneAfterMs;

namespace {

constexpr uint32_t kPollMs = 5;  // the RX task's idle poll

// Polls `up` every kPollMs from `start` for `span` ms. Returns the last
// event, and counts the events of interest.
struct Run {
    Event    last  = Event::None;
    unsigned gone  = 0;
    unsigned ended = 0;
};

Run poll(HostPresence& p, bool up, uint32_t start, uint32_t span) {
    Run r;
    for (uint32_t t = 0; t <= span; t += kPollMs) {
        const Event e = p.update(up, start + t);
        if (e == Event::Gone) ++r.gone;
        if (e == Event::GapEnded) ++r.ended;
        if (e != Event::None) r.last = e;
    }
    return r;
}

} // namespace

void setUp() {}
void tearDown() {}

void test_link_up_is_quiet() {
    HostPresence p;
    const Run r = poll(p, true, 1000, 10000);
    TEST_ASSERT_EQUAL(Event::None, r.last);
    TEST_ASSERT_FALSE(p.down());
    TEST_ASSERT_FALSE(p.gone());
}

// The measured case: isPlugged() reads false for a moment while the host is
// still attached. The session must survive it, and the gap length is kept.
void test_short_gap_keeps_session() {
    HostPresence p;
    TEST_ASSERT_EQUAL(Event::GapStarted, p.update(false, 1000));
    TEST_ASSERT_TRUE(p.down());
    TEST_ASSERT_FALSE(p.gone());
    TEST_ASSERT_EQUAL(Event::None, p.update(false, 1005));
    TEST_ASSERT_EQUAL(Event::GapEnded, p.update(true, 1012));
    TEST_ASSERT_EQUAL_UINT32(12, p.last_gap_ms());
    TEST_ASSERT_FALSE(p.down());
    TEST_ASSERT_FALSE(p.gone());
}

void test_gap_just_under_limit_keeps_session() {
    HostPresence p;
    const Run r = poll(p, false, 500, kGoneAfterMs - kPollMs);
    TEST_ASSERT_EQUAL(0u, r.gone);
    TEST_ASSERT_FALSE(p.gone());
    TEST_ASSERT_EQUAL(Event::GapEnded, p.update(true, 500 + kGoneAfterMs));
    TEST_ASSERT_EQUAL_UINT32(kGoneAfterMs, p.last_gap_ms());
}

// Unplugged: down for kGoneAfterMs ends the session, reported exactly once.
void test_sustained_gap_is_gone_once() {
    HostPresence p;
    const Run r = poll(p, false, 2000, kGoneAfterMs * 3);
    TEST_ASSERT_EQUAL(1u, r.gone);
    TEST_ASSERT_TRUE(p.gone());
    TEST_ASSERT_TRUE(p.down());
}

void test_gone_at_exact_limit() {
    HostPresence p;
    p.update(false, 0);
    TEST_ASSERT_EQUAL(Event::None, p.update(false, kGoneAfterMs - 1));
    TEST_ASSERT_EQUAL(Event::Gone, p.update(false, kGoneAfterMs));
}

// Plugged back in after Gone: Back, not GapEnded, and the state clears so a
// new session can start.
void test_back_after_gone() {
    HostPresence p;
    poll(p, false, 0, kGoneAfterMs + 100);
    TEST_ASSERT_EQUAL(Event::Back, p.update(true, kGoneAfterMs + 5000));
    TEST_ASSERT_EQUAL_UINT32(kGoneAfterMs + 5000, p.last_gap_ms());
    TEST_ASSERT_FALSE(p.gone());
    TEST_ASSERT_FALSE(p.down());
    TEST_ASSERT_EQUAL(Event::None, p.update(true, kGoneAfterMs + 5005));
}

// Gaps once a minute for an hour never end the session.
void test_repeated_short_gaps() {
    HostPresence p;
    unsigned gone = 0;
    unsigned ended = 0;
    for (uint32_t minute = 0; minute < 60; ++minute) {
        const uint32_t base = minute * 60000;
        Run r = poll(p, true, base, 59000);
        gone += r.gone;
        r = poll(p, false, base + 59005, 20);
        gone += r.gone;
        r = poll(p, true, base + 59030, 0);
        gone += r.gone;
        ended += r.ended;
    }
    TEST_ASSERT_EQUAL(0u, gone);
    TEST_ASSERT_EQUAL(60u, ended);
    TEST_ASSERT_FALSE(p.gone());
}

// millis() wraps after about 49.7 days; a gap across the wrap is measured
// correctly in both directions.
void test_wraparound() {
    HostPresence p;
    const uint32_t near = 0xFFFFFFFFu - 4;
    TEST_ASSERT_EQUAL(Event::GapStarted, p.update(false, near));
    TEST_ASSERT_EQUAL(Event::GapEnded, p.update(true, near + 15));  // wraps
    TEST_ASSERT_EQUAL_UINT32(15, p.last_gap_ms());

    HostPresence q;
    q.update(false, near);
    TEST_ASSERT_EQUAL(Event::None, q.update(false, near + kGoneAfterMs - 1));
    TEST_ASSERT_EQUAL(Event::Gone, q.update(false, near + kGoneAfterMs));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_link_up_is_quiet);
    RUN_TEST(test_short_gap_keeps_session);
    RUN_TEST(test_gap_just_under_limit_keeps_session);
    RUN_TEST(test_sustained_gap_is_gone_once);
    RUN_TEST(test_gone_at_exact_limit);
    RUN_TEST(test_back_after_gone);
    RUN_TEST(test_repeated_short_gaps);
    RUN_TEST(test_wraparound);
    return UNITY_END();
}
