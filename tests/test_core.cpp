// Core building blocks in src/native/core: launch codes, sessions and tickets (auth),
// the numbered event history (events), operation objects (operations), byte encodings,
// UTF-8 helpers, system randomness and hashing, clocks. Every wait is bounded. Codes,
// tokens and tickets are only compared with CHECK(a == b) or CHECK(a != b), so a
// failing check never prints a credential.

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/auth.h"
#include "core/bytes.h"
#include "core/clock.h"
#include "core/crypto.h"
#include "core/events.h"
#include "core/gzip.h"
#include "core/json.h"
#include "core/operations.h"
#include "core/strings.h"
#include "core/update_checker.h"
#include "webserver/embedded_assets.h"
#include "webserver/static_files.h"
#include "testing.h"

using namespace edt;

namespace {

int64_t nowMs() { return edt::clock::monotonicUs() / 1000; }

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// Sleeps until the monotonic clock reaches deadlineUs (callers pass near deadlines).
void sleepUntilUs(int64_t deadlineUs) {
  while (edt::clock::monotonicUs() < deadlineUs) sleepMs(5);
}

bool isBase64UrlText(const std::string& s) {
  return std::all_of(s.begin(), s.end(), [](char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
           c == '-' || c == '_';
  });
}

using Bytes = std::vector<uint8_t>;

// Unpadded base64url -> bytes through the standard decoder; nullopt if malformed.
std::optional<Bytes> decodeBase64Url(std::string s) {
  for (char& c : s) c = c == '-' ? '+' : c == '_' ? '/' : c;
  while (s.size() % 4 != 0) s += '=';
  return bytes::parseBase64(s);
}

bool endsWith(const std::string& s, const std::string& suffix) {
  return s.size() >= suffix.size() &&
         s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool contains(const std::string& s, const std::string& part) {
  return s.find(part) != std::string::npos;
}

std::vector<std::string> keysOf(const Json& j) {
  std::vector<std::string> keys;
  for (auto it = j.begin(); it != j.end(); ++it) keys.push_back(it.key());
  return keys;
}

std::string hexOf(const std::string& raw) {
  return bytes::toHex(reinterpret_cast<const uint8_t*>(raw.data()), raw.size(), false);
}

auth::Check authorizeHeader(auth::SessionManager& sm, const std::string& header) {
  auth::SessionInfo info;
  return sm.authorize(header, &info);
}

auth::Check authorizeToken(auth::SessionManager& sm, const std::string& token) {
  return authorizeHeader(sm, "Bearer " + token);
}

auth::Exchanged newSession(auth::SessionManager& sm) {
  auto ex = sm.exchange(sm.issueLaunchCode());
  if (!ex) FAIL("exchange of a fresh launch code failed");
  return *ex;
}

struct SseMessage {
  uint64_t id;
  Json data;
};

// Splits "id: N\ndata: <json>\n\n" messages; fails the test on anything else.
std::vector<SseMessage> parseMessages(const std::string& text) {
  std::vector<SseMessage> out;
  size_t pos = 0;
  while (pos < text.size()) {
    const size_t end = text.find("\n\n", pos);
    if (end == std::string::npos) FAIL("incomplete SSE message");
    const std::string msg = text.substr(pos, end - pos);
    const size_t nl = msg.find('\n');
    if (msg.compare(0, 4, "id: ") != 0 || nl == std::string::npos ||
        msg.compare(nl + 1, 6, "data: ") != 0 || msg.find('\n', nl + 1) != std::string::npos ||
        msg.find('\r') != std::string::npos)
      FAIL("malformed SSE message");
    out.push_back(SseMessage{std::stoull(msg.substr(4, nl - 4)), Json::parse(msg.substr(nl + 7))});
    pos = end + 2;
  }
  return out;
}

// Everything after `cursor`, read in one call.
std::string readAll(const events::EventHub& hub, uint64_t cursor) {
  std::string out;
  hub.read(cursor, UINT64_MAX, SIZE_MAX, out);
  return out;
}

using Cursor = events::EventHub::Cursor;

}  // namespace

// ------------------------------------------------------------------ auth ----

EDT_TEST(auth_default_limits_match_docs) {
  const auth::Limits l;
  CHECK_EQ(l.codeTtlUs, int64_t{60} * 1000000);
  CHECK_EQ(l.ticketTtlUs, int64_t{15} * 1000000);
  CHECK_EQ(l.sessionTtlUs, int64_t{8} * 3600 * 1000000);
  CHECK_EQ(l.maxCodes, size_t{8});
  CHECK_EQ(l.maxSessions, size_t{16});
}

EDT_TEST(auth_launch_codes_carry_256_random_bits) {
  auth::SessionManager sm;
  std::set<std::string> seen;
  for (int i = 0; i < 64; ++i) {
    const std::string code = sm.issueLaunchCode();
    CHECK_EQ(code.size(), size_t{43});
    CHECK(isBase64UrlText(code));
    const auto raw = decodeBase64Url(code);
    CHECK(raw.has_value());
    CHECK_EQ(raw->size(), size_t{32});  // 256 bits, more than the required 192
    seen.insert(code);
  }
  CHECK_EQ(seen.size(), size_t{64});
}

EDT_TEST(auth_exchange_issues_an_8_hour_session_once) {
  auth::SessionManager sm;
  const std::string code = sm.issueLaunchCode();
  const int64_t wallBefore = edt::clock::wallUs();
  const auto ex = sm.exchange(code);
  const int64_t wallAfter = edt::clock::wallUs();
  CHECK(ex.has_value());
  CHECK_EQ(ex->token.size(), size_t{43});
  CHECK(isBase64UrlText(ex->token));
  CHECK_EQ(decodeBase64Url(ex->token).value_or(Bytes{}).size(), size_t{32});
  CHECK(ex->token != code);
  const int64_t ttl = auth::Limits().sessionTtlUs;
  CHECK(ex->session.expiresAtUs >= wallBefore + ttl);
  CHECK(ex->session.expiresAtUs <= wallAfter + ttl);
  CHECK(!sm.exchange(code).has_value());  // single use
  auth::SessionInfo info;
  CHECK_EQ(sm.authorize("Bearer " + ex->token, &info), auth::Check::Ok);
  CHECK_EQ(info.sessionId, ex->session.sessionId);
  CHECK_EQ(info.expiresAtUs, ex->session.expiresAtUs);
  CHECK(sm.sessionValid(ex->session.sessionId));
  CHECK_EQ(sm.sessionCount(), size_t{1});
}

EDT_TEST(auth_exchange_rejects_unknown_codes) {
  auth::SessionManager sm;
  const std::string code = sm.issueLaunchCode();
  std::string altered = code;
  altered[5] = altered[5] == 'A' ? 'B' : 'A';
  for (const std::string& bad : {std::string(), std::string("not-a-code"), std::string(43, 'A'),
                                 code.substr(0, 42), code + "A", " " + code, altered})
    CHECK(!sm.exchange(bad).has_value());
  CHECK(sm.exchange(code).has_value());  // failed attempts do not consume the real code
  CHECK_EQ(sm.sessionCount(), size_t{1});
}

EDT_TEST(auth_session_ids_and_tokens_are_distinct) {
  auth::SessionManager sm;
  const auto a = newSession(sm);
  const auto b = newSession(sm);
  CHECK(a.token != b.token);
  CHECK(a.session.sessionId != b.session.sessionId);
  CHECK_EQ(sm.sessionCount(), size_t{2});
}

EDT_TEST(auth_nothing_survives_a_new_manager) {
  auth::SessionManager before;
  const auto ex = newSession(before);
  const std::string code = before.issueLaunchCode();
  const auth::Ticket ticket = before.issueTicket(ex.session, 0);
  auth::SessionManager after;  // what a restarted process starts with
  CHECK(!after.exchange(code).has_value());
  CHECK_EQ(authorizeToken(after, ex.token), auth::Check::Unauthorized);
  CHECK(!after.redeemTicket(ticket.ticket).has_value());
}

EDT_TEST(auth_expired_code_is_rejected) {
  auth::Limits l;
  l.codeTtlUs = 0;  // expired as soon as it is issued
  auth::SessionManager sm(l);
  CHECK(!sm.exchange(sm.issueLaunchCode()).has_value());
  CHECK_EQ(sm.sessionCount(), size_t{0});
}

EDT_TEST(auth_code_expires_after_its_ttl) {
  auth::Limits l;
  l.codeTtlUs = 300 * 1000;
  auth::SessionManager sm(l);
  const int64_t t0 = edt::clock::monotonicUs();
  const std::string early = sm.issueLaunchCode();
  const std::string late = sm.issueLaunchCode();
  const int64_t issued = edt::clock::monotonicUs();
  const bool redeemed = sm.exchange(early).has_value();
  if (edt::clock::monotonicUs() - t0 < l.codeTtlUs) CHECK(redeemed);  // only if still in time
  sleepUntilUs(issued + l.codeTtlUs + 50 * 1000);
  CHECK(!sm.exchange(late).has_value());
}

EDT_TEST(auth_expired_session_reports_expired) {
  auth::Limits l;
  l.sessionTtlUs = 0;
  auth::SessionManager sm(l);
  const auto ex = newSession(sm);
  CHECK(!sm.sessionValid(ex.session.sessionId));
  CHECK_EQ(authorizeToken(sm, ex.token), auth::Check::Expired);
  CHECK_EQ(authorizeToken(sm, ex.token), auth::Check::Expired);  // still known as expired
  CHECK_EQ(authorizeToken(sm, std::string(43, 'A')), auth::Check::Unauthorized);
}

EDT_TEST(auth_session_expires_after_its_ttl) {
  auth::Limits l;
  l.sessionTtlUs = 300 * 1000;
  auth::SessionManager sm(l);
  const int64_t t0 = edt::clock::monotonicUs();
  const auto ex = newSession(sm);
  const int64_t issued = edt::clock::monotonicUs();
  const auth::Check first = authorizeToken(sm, ex.token);
  if (edt::clock::monotonicUs() - t0 < l.sessionTtlUs) CHECK_EQ(first, auth::Check::Ok);
  sleepUntilUs(issued + l.sessionTtlUs + 50 * 1000);
  CHECK(!sm.sessionValid(ex.session.sessionId));
  CHECK_EQ(authorizeToken(sm, ex.token), auth::Check::Expired);
}

EDT_TEST(auth_keeps_at_most_8_unredeemed_codes) {
  auth::SessionManager sm;
  std::vector<std::string> codes;
  for (int i = 0; i < 9; ++i) codes.push_back(sm.issueLaunchCode());
  CHECK(!sm.exchange(codes[0]).has_value());  // the oldest one was dropped
  for (int i = 1; i < 9; ++i) CHECK(sm.exchange(codes[i]).has_value());

  auth::SessionManager other;  // a redeemed code no longer counts
  std::vector<std::string> more;
  for (int i = 0; i < 8; ++i) more.push_back(other.issueLaunchCode());
  CHECK(other.exchange(more[0]).has_value());
  more.push_back(other.issueLaunchCode());
  for (int i = 1; i < 9; ++i) CHECK(other.exchange(more[i]).has_value());
}

EDT_TEST(auth_rejects_malformed_authorization) {
  auth::SessionManager sm;
  const auto ex = newSession(sm);
  const std::string& t = ex.token;
  std::string altered = t, recased = t;
  altered[10] = altered[10] == 'A' ? 'B' : 'A';
  for (char& c : recased) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
      c = static_cast<char>(c ^ 0x20);
      break;
    }
  }
  const std::vector<std::string> bad = {
      "", "Bearer", "Bearer ", t, "Basic " + t, "Token " + t, "Bearer" + t, "Bearer:" + t,
      " Bearer " + t, "Bearer " + t.substr(0, 42), "Bearer " + t + "A", "Bearer " + altered,
      "Bearer " + t.substr(0, 20) + " " + t.substr(20), "Bearer " + t + " extra",
      "Bearer " + std::string(10000, 'A')};
  for (const auto& h : bad) CHECK(authorizeHeader(sm, h) == auth::Check::Unauthorized);
  if (recased != t) CHECK(authorizeHeader(sm, "Bearer " + recased) == auth::Check::Unauthorized);
  // The scheme name is case-insensitive (RFC 7235); the token is not.
  CHECK(authorizeHeader(sm, "bearer " + t) == auth::Check::Ok);
  CHECK(authorizeHeader(sm, "BEARER " + t) == auth::Check::Ok);
  CHECK(authorizeToken(sm, t) == auth::Check::Ok);
}

EDT_TEST(auth_revokes_the_oldest_of_17_sessions) {
  auth::SessionManager sm;
  std::vector<auth::Exchanged> s;
  for (int i = 0; i < 17; ++i) s.push_back(newSession(sm));
  CHECK_EQ(sm.sessionCount(), size_t{16});
  CHECK(authorizeToken(sm, s[0].token) != auth::Check::Ok);
  CHECK(!sm.sessionValid(s[0].session.sessionId));
  for (int i = 1; i < 17; ++i) CHECK(authorizeToken(sm, s[i].token) == auth::Check::Ok);
}

EDT_TEST(auth_memory_of_expired_sessions_is_bounded) {
  auth::Limits l;
  l.sessionTtlUs = 0;
  l.maxRememberedExpired = 2;
  auth::SessionManager sm(l);
  const auto a = newSession(sm);
  const auto b = newSession(sm);
  const auto c = newSession(sm);
  CHECK(authorizeToken(sm, c.token) == auth::Check::Expired);
  CHECK(authorizeToken(sm, b.token) == auth::Check::Expired);
  // Only the newest expired sessions are remembered; older ones are merely unknown.
  CHECK(authorizeToken(sm, a.token) == auth::Check::Unauthorized);
}

EDT_TEST(auth_ticket_binds_session_and_cursor_once) {
  auth::SessionManager sm;
  const auto ex = newSession(sm);
  const int64_t wallBefore = edt::clock::wallUs();
  const auth::Ticket t = sm.issueTicket(ex.session, 1520);
  const int64_t wallAfter = edt::clock::wallUs();
  CHECK_EQ(t.ticket.size(), size_t{43});
  CHECK(isBase64UrlText(t.ticket));
  CHECK(t.ticket != ex.token);
  const int64_t ttl = auth::Limits().ticketTtlUs;
  CHECK(t.expiresAtUs >= wallBefore + ttl && t.expiresAtUs <= wallAfter + ttl);
  CHECK(authorizeToken(sm, t.ticket) == auth::Check::Unauthorized);  // not a bearer token
  CHECK(!sm.redeemTicket(ex.token).has_value());                     // a token is no ticket
  const auto claim = sm.redeemTicket(t.ticket);
  CHECK(claim.has_value());
  CHECK_EQ(claim->session.sessionId, ex.session.sessionId);
  CHECK_EQ(claim->session.expiresAtUs, ex.session.expiresAtUs);
  CHECK_EQ(claim->afterEventId, uint64_t{1520});
  CHECK(!sm.redeemTicket(t.ticket).has_value());  // single use
  for (const std::string& bad : {std::string(), std::string("x"), std::string(300, 'A')})
    CHECK(!sm.redeemTicket(bad).has_value());
}

EDT_TEST(auth_tickets_stay_with_their_own_session) {
  auth::SessionManager sm;
  const auto a = newSession(sm);
  const auto b = newSession(sm);
  const auth::Ticket ta = sm.issueTicket(a.session, 5);
  const auth::Ticket tb = sm.issueTicket(b.session, 9);
  CHECK(ta.ticket != tb.ticket);
  const auto cb = sm.redeemTicket(tb.ticket);
  const auto ca = sm.redeemTicket(ta.ticket);
  CHECK(ca.has_value() && cb.has_value());
  CHECK_EQ(ca->session.sessionId, a.session.sessionId);
  CHECK_EQ(ca->afterEventId, uint64_t{5});
  CHECK_EQ(cb->session.sessionId, b.session.sessionId);
  CHECK_EQ(cb->afterEventId, uint64_t{9});
}

EDT_TEST(auth_ticket_expires) {
  auth::Limits zero;
  zero.ticketTtlUs = 0;
  auth::SessionManager sm(zero);
  const auto ex = newSession(sm);
  CHECK(!sm.redeemTicket(sm.issueTicket(ex.session, 0).ticket).has_value());

  auth::Limits l;
  l.ticketTtlUs = 300 * 1000;
  auth::SessionManager timed(l);
  const auto s = newSession(timed);
  const int64_t t0 = edt::clock::monotonicUs();
  const auth::Ticket early = timed.issueTicket(s.session, 1);
  const auth::Ticket late = timed.issueTicket(s.session, 2);
  const int64_t issued = edt::clock::monotonicUs();
  const bool redeemed = timed.redeemTicket(early.ticket).has_value();
  if (edt::clock::monotonicUs() - t0 < l.ticketTtlUs) CHECK(redeemed);
  sleepUntilUs(issued + l.ticketTtlUs + 50 * 1000);
  CHECK(!timed.redeemTicket(late.ticket).has_value());
}

EDT_TEST(auth_keeps_a_bounded_number_of_tickets) {
  auth::SessionManager sm;
  const auto ex = newSession(sm);
  const size_t max = auth::Limits().maxTickets;
  std::vector<std::string> tickets;
  for (size_t i = 0; i <= max; ++i) tickets.push_back(sm.issueTicket(ex.session, i).ticket);
  CHECK(!sm.redeemTicket(tickets[0]).has_value());  // the oldest one was dropped
  for (size_t i = 1; i <= max; ++i) CHECK(sm.redeemTicket(tickets[i]).has_value());
}

EDT_TEST(auth_ticket_fails_once_its_session_ended) {
  auth::SessionManager sm;
  std::vector<auth::Exchanged> s;
  s.push_back(newSession(sm));
  const auth::Ticket first = sm.issueTicket(s[0].session, 0);
  for (int i = 0; i < 16; ++i) s.push_back(newSession(sm));  // revokes s[0]
  CHECK(!sm.redeemTicket(first.ticket).has_value());

  auth::Limits l;
  l.sessionTtlUs = 0;
  auth::SessionManager expired(l);
  const auto e = newSession(expired);
  CHECK(!expired.redeemTicket(expired.issueTicket(e.session, 0).ticket).has_value());
}

EDT_TEST(auth_revoke_all_invalidates_codes_sessions_and_tickets) {
  auth::SessionManager sm;
  const auto a = newSession(sm);
  const auto b = newSession(sm);
  const std::string code = sm.issueLaunchCode();
  const auth::Ticket ticket = sm.issueTicket(a.session, 0);
  CHECK_EQ(sm.sessionCount(), size_t{2});
  sm.revokeAll();
  CHECK_EQ(sm.sessionCount(), size_t{0});
  CHECK(!sm.sessionValid(a.session.sessionId));
  CHECK(!sm.sessionValid(b.session.sessionId));
  CHECK(authorizeToken(sm, a.token) != auth::Check::Ok);
  CHECK(authorizeToken(sm, b.token) != auth::Check::Ok);
  CHECK(!sm.exchange(code).has_value());
  CHECK(!sm.redeemTicket(ticket.ticket).has_value());
}

// Regression: a limit of 0 looped forever (codes, tickets) or erased end() (sessions).
EDT_TEST(auth_zero_limits_do_not_hang) {
  auth::Limits l;
  l.maxCodes = 0;
  l.maxSessions = 0;
  l.maxTickets = 0;
  auth::SessionManager sm(l);
  for (int i = 0; i < 3; ++i) {
    const auto ex = sm.exchange(sm.issueLaunchCode());
    if (ex) sm.redeemTicket(sm.issueTicket(ex->session, 0).ticket);
  }
  CHECK(sm.sessionCount() <= 1u);
}

EDT_TEST(auth_is_thread_safe) {
  auth::Limits l;
  l.maxCodes = l.maxSessions = l.maxTickets = 1000;
  auth::SessionManager sm(l);
  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&] {
      for (int i = 0; i < 50; ++i) {
        const auto ex = sm.exchange(sm.issueLaunchCode());
        if (!ex || authorizeToken(sm, ex->token) != auth::Check::Ok) {
          ++failures;
          continue;
        }
        const auto claim = sm.redeemTicket(sm.issueTicket(ex->session, 7).ticket);
        if (!claim || claim->session.sessionId != ex->session.sessionId) ++failures;
      }
    });
  }
  for (auto& th : threads) th.join();
  CHECK_EQ(failures.load(), 0);
  CHECK_EQ(sm.sessionCount(), size_t{200});
}

// ---------------------------------------------------------------- events ----

EDT_TEST(events_default_limits_match_docs) {
  const events::Limits l;
  CHECK_EQ(l.historyEvents, size_t{4096});
  CHECK_EQ(l.historyBytes, size_t{16} * 1024 * 1024);
  CHECK_EQ(l.maxStreams, size_t{8});
  CHECK_EQ(events::EventHub().maxStreams(), size_t{8});
}

EDT_TEST(events_empty_hub) {
  events::EventHub hub;
  CHECK_EQ(hub.lastEventId(), uint64_t{0});
  CHECK_EQ(hub.firstEventId(), uint64_t{1});
  CHECK_EQ(hub.checkCursor(0), Cursor::Ok);
  CHECK_EQ(hub.checkCursor(1), Cursor::Invalid);
  CHECK_EQ(hub.lagBytes(0), size_t{0});
  uint64_t cursor = 0;
  std::string out;
  CHECK_EQ(hub.read(cursor, UINT64_MAX, 1 << 20, out), Cursor::Ok);
  CHECK(out.empty());
  CHECK_EQ(cursor, uint64_t{0});
  CHECK(!hub.closed());
  CHECK_EQ(hub.streamCount(), size_t{0});
}

EDT_TEST(events_messages_are_numbered_from_1) {
  events::EventHub hub;
  Json payload = Json::object();
  payload["channelId"] = "ch-1";
  payload["byteCount"] = 3;
  CHECK_EQ(hub.publish("data", payload, 1700000000000123), uint64_t{1});
  for (uint64_t id = 2; id <= 50; ++id) CHECK_EQ(hub.publish("x", Json::object(), 0), id);
  CHECK_EQ(hub.lastEventId(), uint64_t{50});
  CHECK_EQ(hub.firstEventId(), uint64_t{1});
  const std::string all = readAll(hub, 0);
  CHECK(all.compare(0, 13, "id: 1\ndata: {") == 0);
  const auto msgs = parseMessages(all);
  CHECK_EQ(msgs.size(), size_t{50});
  for (size_t i = 0; i < msgs.size(); ++i) {
    CHECK_EQ(msgs[i].id, uint64_t{i + 1});
    CHECK_EQ(msgs[i].data.at("eventId"), Json(std::to_string(i + 1)));
  }
  const Json& first = msgs[0].data;
  CHECK_EQ(keysOf(first),
           (std::vector<std::string>{"eventId", "type", "timestampUs", "channelId", "byteCount"}));
  CHECK_EQ(first.at("type"), Json("data"));
  CHECK_EQ(first.at("timestampUs"), Json("1700000000000123"));
  CHECK_EQ(first.at("byteCount"), Json(3));
}

EDT_TEST(events_payload_text_never_breaks_the_frame) {
  events::EventHub hub;
  const char kText[] = "line1\r\nline2\n\nend\0tail";
  const std::string text(kText, sizeof kText - 1);
  Json payload = Json::object();
  payload["text"] = text;
  payload["bad"] = std::string("ok\xFF\xFE");
  hub.publish("x", payload, 0);
  const std::string all = readAll(hub, 0);
  CHECK(str::isValidUtf8(all));
  const auto msgs = parseMessages(all);  // exactly one data line, no raw CR or LF
  CHECK_EQ(msgs.size(), size_t{1});
  CHECK_EQ(msgs[0].data.at("text"), Json(text));
  CHECK(contains(msgs[0].data.at("bad").get<std::string>(), "\xEF\xBF\xBD"));  // U+FFFD
}

EDT_TEST(events_history_keeps_the_newest_4096) {
  events::EventHub hub;
  for (int i = 0; i < 4100; ++i) hub.publish("x", Json::object(), 0);
  CHECK_EQ(hub.lastEventId(), uint64_t{4100});
  CHECK_EQ(hub.firstEventId(), uint64_t{5});
  CHECK_EQ(hub.checkCursor(4), Cursor::Ok);  // the client has 4 and gets 5..4100
  CHECK_EQ(hub.checkCursor(3), Cursor::Evicted);
  CHECK_EQ(hub.checkCursor(0), Cursor::Evicted);
  CHECK_EQ(hub.checkCursor(4100), Cursor::Ok);
  CHECK_EQ(hub.checkCursor(4101), Cursor::Invalid);
  const auto msgs = parseMessages(readAll(hub, 4));
  CHECK_EQ(msgs.size(), size_t{4096});
  CHECK_EQ(msgs.front().id, uint64_t{5});
  CHECK_EQ(msgs.back().id, uint64_t{4100});
}

EDT_TEST(events_history_keeps_at_most_16_mib) {
  events::EventHub hub;
  const size_t limit = size_t{16} * 1024 * 1024;
  Json payload = Json::object();
  payload["data"] = std::string(64 * 1024, 'A');
  for (int i = 0; i < 300; ++i) hub.publish("data", payload, 0);  // about 19 MiB
  CHECK_EQ(hub.lastEventId(), uint64_t{300});
  CHECK(hub.firstEventId() > 1);
  const uint64_t cursor = hub.firstEventId() - 1;
  CHECK_EQ(hub.checkCursor(cursor), Cursor::Ok);
  CHECK_EQ(hub.checkCursor(cursor - 1), Cursor::Evicted);
  const std::string held = readAll(hub, cursor);
  const size_t one = held.size() / static_cast<size_t>(hub.lastEventId() - cursor);
  CHECK(held.size() <= limit);
  CHECK(held.size() + 2 * one > limit);  // evicts no more than needed
  CHECK_EQ(hub.lagBytes(cursor), held.size());
}

EDT_TEST(events_read_checks_the_cursor_and_limit_id) {
  events::Limits l;
  l.historyEvents = 4;
  events::EventHub hub(l);
  for (int i = 0; i < 10; ++i) hub.publish("x", Json::object(), 0);
  CHECK_EQ(hub.firstEventId(), uint64_t{7});
  std::string out = "keep";
  uint64_t cursor = 5;
  CHECK_EQ(hub.read(cursor, UINT64_MAX, SIZE_MAX, out), Cursor::Evicted);
  CHECK_EQ(cursor, uint64_t{5});
  cursor = 11;
  CHECK_EQ(hub.read(cursor, UINT64_MAX, SIZE_MAX, out), Cursor::Invalid);
  CHECK_EQ(cursor, uint64_t{11});
  CHECK_EQ(out, std::string("keep"));
  out.clear();
  cursor = 6;
  CHECK_EQ(hub.read(cursor, 8, SIZE_MAX, out), Cursor::Ok);  // ids in (6, 8]
  CHECK_EQ(cursor, uint64_t{8});
  const auto msgs = parseMessages(out);
  CHECK_EQ(msgs.size(), size_t{2});
  CHECK(msgs[0].id == 7u && msgs[1].id == 8u);
  out.clear();
  CHECK_EQ(hub.read(cursor, 8, SIZE_MAX, out), Cursor::Ok);
  CHECK(out.empty());
  CHECK_EQ(cursor, uint64_t{8});
  CHECK_EQ(hub.read(cursor, UINT64_MAX, SIZE_MAX, out), Cursor::Ok);
  CHECK_EQ(cursor, uint64_t{10});
  CHECK_EQ(parseMessages(out).size(), size_t{2});
}

EDT_TEST(events_read_respects_max_bytes) {
  events::EventHub hub;
  Json payload = Json::object();
  for (int i = 0; i < 20; ++i) {
    payload["n"] = std::string(static_cast<size_t>(i) * 37, 'z');
    hub.publish("x", payload, 0);
  }
  const std::string all = readAll(hub, 0);
  uint64_t cursor = 0;
  std::string out;
  while (cursor < hub.lastEventId()) {  // a 1-byte budget still yields one message per call
    const uint64_t before = cursor;
    CHECK_EQ(hub.read(cursor, UINT64_MAX, 1, out), Cursor::Ok);
    CHECK_EQ(cursor, before + 1);
  }
  CHECK(out == all);
  cursor = 0;
  std::string chunked;
  const size_t budget = all.size() / 7;
  for (int calls = 0; cursor < hub.lastEventId() && calls < 100; ++calls) {
    std::string part;
    const uint64_t before = cursor;
    CHECK_EQ(hub.read(cursor, UINT64_MAX, budget, part), Cursor::Ok);
    CHECK(cursor > before);
    CHECK_EQ(parseMessages(part).size(), static_cast<size_t>(cursor - before));
    chunked += part;
  }
  CHECK(chunked == all);
}

EDT_TEST(events_lag_bytes_count_what_is_still_to_send) {
  events::EventHub hub;
  for (int i = 0; i < 30; ++i) hub.publish("x", Json{{"i", i}}, 0);
  for (uint64_t c = 0; c <= hub.lastEventId(); ++c) CHECK_EQ(hub.lagBytes(c), readAll(hub, c).size());
  CHECK_EQ(hub.lagBytes(hub.lastEventId()), size_t{0});
}

EDT_TEST(events_wait_returns_on_publish) {
  events::EventHub hub;
  hub.publish("x", Json::object(), 0);
  const uint64_t cursor = hub.lastEventId();
  int64_t start = nowMs();
  hub.waitFor(cursor - 1, 5000);  // an event after that cursor already exists
  CHECK(nowMs() - start < 1000);
  std::thread publisher([&] {
    sleepMs(50);
    hub.publish("x", Json::object(), 0);
  });
  start = nowMs();
  hub.waitFor(cursor, 5000);
  const int64_t waited = nowMs() - start;
  const uint64_t seen = hub.lastEventId();
  publisher.join();
  CHECK(waited < 3000);
  CHECK_EQ(seen, cursor + 1);
}

EDT_TEST(events_wait_times_out) {
  events::EventHub hub;
  const int64_t start = nowMs();
  hub.waitFor(0, 100);
  const int64_t waited = nowMs() - start;
  CHECK(waited >= 50);
  CHECK(waited < 3000);
}

EDT_TEST(events_wake_and_close_release_waiters) {
  events::EventHub hub;
  std::atomic<bool> done{false};
  std::thread waker([&] {  // keeps waking: a wake() before waitFor() starts is not kept
    const int64_t until = nowMs() + 5000;
    while (!done && nowMs() < until) {
      hub.wake();
      sleepMs(10);
    }
  });
  int64_t start = nowMs();
  hub.waitFor(0, 5000);
  const int64_t waitedForWake = nowMs() - start;
  done = true;
  waker.join();
  CHECK(waitedForWake < 3000);
  CHECK(!hub.closed());
  std::thread closer([&] {
    sleepMs(50);
    hub.close();
  });
  start = nowMs();
  hub.waitFor(0, 5000);
  const int64_t waitedForClose = nowMs() - start;
  closer.join();
  CHECK(waitedForClose < 3000);
  CHECK(hub.closed());
  start = nowMs();
  hub.waitFor(0, 5000);  // once closed, waiters return at once
  CHECK(nowMs() - start < 1000);
}

EDT_TEST(events_stream_slots_are_limited) {
  events::EventHub hub;
  for (int i = 0; i < 8; ++i) CHECK(hub.acquireStream());
  CHECK(!hub.acquireStream());
  CHECK_EQ(hub.streamCount(), size_t{8});
  hub.releaseStream();
  CHECK_EQ(hub.streamCount(), size_t{7});
  CHECK(hub.acquireStream());
  CHECK(!hub.acquireStream());
  for (int i = 0; i < 8; ++i) hub.releaseStream();
  CHECK_EQ(hub.streamCount(), size_t{0});
  hub.close();
  CHECK(!hub.acquireStream());  // no new streams once the service shuts down

  events::Limits l;
  l.maxStreams = 2;
  events::EventHub small(l);
  CHECK_EQ(small.maxStreams(), size_t{2});
  CHECK(small.acquireStream());
  CHECK(small.acquireStream());
  CHECK(!small.acquireStream());
}

EDT_TEST(events_control_message_format) {
  Json ready = Json::object();
  ready["instanceId"] = "0123456789abcdef0123456789abcdef";
  ready["eventId"] = "42";
  const std::string m = events::controlMessage("ready", ready);
  const std::string head = "event: ready\ndata: ";
  CHECK(m.compare(0, head.size(), head) == 0);
  CHECK(endsWith(m, "\n\n"));
  const std::string data = m.substr(head.size(), m.size() - head.size() - 2);
  CHECK(data.find('\n') == std::string::npos);
  CHECK_EQ(Json::parse(data), ready);
  CHECK_EQ(events::controlMessage("shutdown", Json::object()),
           std::string("event: shutdown\ndata: {}\n\n"));
}

EDT_TEST(events_parallel_publishers_get_unique_ids) {
  events::EventHub hub;
  std::mutex m;
  std::vector<uint64_t> ids;
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&] {
      std::vector<uint64_t> mine;
      for (int i = 0; i < 500; ++i) mine.push_back(hub.publish("x", Json::object(), 0));
      std::lock_guard<std::mutex> lock(m);
      ids.insert(ids.end(), mine.begin(), mine.end());
    });
  }
  for (auto& th : threads) th.join();
  std::sort(ids.begin(), ids.end());
  CHECK_EQ(ids.size(), size_t{2000});
  size_t wrong = 0;
  for (size_t i = 0; i < ids.size(); ++i) wrong += ids[i] != i + 1;
  const auto msgs = parseMessages(readAll(hub, 0));
  CHECK_EQ(msgs.size(), size_t{2000});
  for (size_t i = 0; i < msgs.size(); ++i) wrong += msgs[i].id != i + 1;
  CHECK_EQ(wrong, size_t{0});
}

EDT_TEST(events_publish_json_fields_matches_publish_schema) {
  events::EventHub hub;
  const uint64_t id1 = hub.publishJsonFields(
      "data", "\"channelId\":\"ch-1\",\"direction\":\"rx\",\"byteCount\":3,\"data\":\"AQID\"", 123456);
  const uint64_t id2 = hub.publishJsonFields("ping", "", 789000);
  CHECK_EQ(id1, uint64_t{1});
  CHECK_EQ(id2, uint64_t{2});
  const auto msgs = parseMessages(readAll(hub, 0));
  CHECK_EQ(msgs.size(), size_t{2});
  CHECK_EQ(msgs[0].id, uint64_t{1});
  CHECK_EQ(msgs[0].data.at("eventId"), Json("1"));
  CHECK_EQ(msgs[0].data.at("type"), Json("data"));
  CHECK_EQ(msgs[0].data.at("timestampUs"), Json("123456"));
  CHECK_EQ(msgs[0].data.at("channelId"), Json("ch-1"));
  CHECK_EQ(msgs[0].data.at("direction"), Json("rx"));
  CHECK_EQ(msgs[0].data.at("byteCount"), Json(3));
  CHECK_EQ(msgs[0].data.at("data"), Json("AQID"));
  CHECK_EQ(msgs[1].data.at("eventId"), Json("2"));
  CHECK_EQ(msgs[1].data.at("type"), Json("ping"));
  CHECK_EQ(msgs[1].data.at("timestampUs"), Json("789000"));
}

// ------------------------------------------------------------ operations ----

EDT_TEST(ops_default_limits_match_docs) {
  const ops::Limits l;
  CHECK_EQ(l.maxPending, size_t{64});
  CHECK_EQ(l.maxPendingPerChannel, size_t{16});
  CHECK_EQ(l.maxRetained, size_t{4096});
  CHECK_EQ(l.retentionUs, int64_t{600} * 1000000);
}

EDT_TEST(ops_create_and_find) {
  ops::OperationStore st;
  ops::Operation& a = st.create(ops::Kind::Send, "ch-1", 1000);
  ops::Operation& b = st.create(ops::Kind::ProjectSave, "", 2000);
  CHECK_EQ(a.id, std::string("op-1"));
  CHECK_EQ(b.id, std::string("op-2"));
  CHECK_EQ(a.kind, ops::Kind::Send);
  CHECK_EQ(a.state, ops::State::Queued);
  CHECK_EQ(a.channelId, std::string("ch-1"));
  CHECK_EQ(a.createdAtUs, int64_t{1000});
  CHECK_EQ(a.updatedAtUs, int64_t{1000});
  CHECK(a.result.is_null() && !a.error && !a.bytesWritten);
  CHECK(st.find("op-1") == &a);
  CHECK(st.find("op-2") == &b);
  CHECK(st.findSeq(b.seq) == &b);
  for (const char* bad : {"", "op-", "op-0", "op-01", "op-3", "OP-1", "op-1x", "op--1", "op- 1",
                          "op-+1", "xop-1", "op-1 ", "op-18446744073709551616",
                          "op-99999999999999999999", "op-184467440737095516150"})
    CHECK(st.find(bad) == nullptr);
}

EDT_TEST(ops_global_quota) {
  ops::OperationStore st;
  std::vector<ops::Operation*> made;
  for (int i = 0; i < 64; ++i) {
    const std::string ch = i % 2 ? "ch-" + std::to_string(i % 8) : std::string();
    CHECK(st.canCreate(ch));
    made.push_back(&st.create(i % 2 ? ops::Kind::Send : ops::Kind::ProjectLoad, ch, 0));
  }
  CHECK_EQ(st.pendingCount(), size_t{64});
  CHECK(!st.canCreate("ch-1"));
  CHECK(!st.canCreate("ch-new"));
  CHECK(!st.canCreate(""));
  st.setRunning(*made[3], 1);
  CHECK(!st.canCreate("ch-new"));  // running operations still count
  CHECK(st.finish(*made[3], ops::State::Succeeded, 2, 2));
  CHECK_EQ(st.pendingCount(), size_t{63});
  CHECK(st.canCreate("ch-new"));
  CHECK(st.canCreate(""));
}

EDT_TEST(ops_per_channel_quota) {
  ops::OperationStore st;
  std::vector<ops::Operation*> a;
  for (int i = 0; i < 16; ++i) {
    CHECK(st.canCreate("ch-a"));
    a.push_back(&st.create(ops::Kind::Send, "ch-a", 0));
  }
  CHECK(!st.canCreate("ch-a"));
  CHECK(st.canCreate("ch-b"));
  CHECK(st.canCreate(""));
  CHECK_EQ(st.pendingFor("ch-a"), size_t{16});
  CHECK_EQ(st.pendingFor("ch-b"), size_t{0});
  st.create(ops::Kind::ProjectLoad, "", 0);  // project operations have no channel
  CHECK_EQ(st.pendingCount(), size_t{17});
  CHECK_EQ(st.pendingFor("ch-a"), size_t{16});
  st.setRunning(*a[0], 1);
  CHECK(!st.canCreate("ch-a"));
  CHECK(st.finish(*a[0], ops::State::Failed, 2, 2));
  CHECK_EQ(st.pendingFor("ch-a"), size_t{15});
  CHECK(st.canCreate("ch-a"));
}

EDT_TEST(ops_state_transitions) {
  ops::OperationStore st;
  ops::Operation& op = st.create(ops::Kind::Open, "ch-1", 100);
  CHECK(!st.finish(op, ops::State::Running, 150, 150));  // not a terminal state
  CHECK(!st.finish(op, ops::State::Queued, 150, 150));
  CHECK_EQ(op.state, ops::State::Queued);
  st.setRunning(op, 200);
  CHECK_EQ(op.state, ops::State::Running);
  CHECK_EQ(op.createdAtUs, int64_t{100});
  CHECK_EQ(op.updatedAtUs, int64_t{200});
  CHECK(st.finish(op, ops::State::Cancelled, 300, 300));
  CHECK_EQ(op.state, ops::State::Cancelled);
  CHECK_EQ(op.updatedAtUs, int64_t{300});
  CHECK(!st.finish(op, ops::State::Succeeded, 400, 400));  // one terminal state only
  st.setRunning(op, 500);
  CHECK_EQ(op.state, ops::State::Cancelled);
  CHECK_EQ(op.updatedAtUs, int64_t{300});
  ops::Operation& queued = st.create(ops::Kind::Close, "ch-1", 600);
  st.create(ops::Kind::Close, "ch-1", 600);
  CHECK(st.finish(queued, ops::State::Failed, 700, 700));  // queued -> terminal directly
  CHECK(!st.finish(queued, ops::State::Failed, 800, 800));
  CHECK_EQ(st.pendingCount(), size_t{1});  // each operation counted once
  CHECK_EQ(st.pendingFor("ch-1"), size_t{1});
  CHECK(!ops::isTerminal(ops::State::Queued) && !ops::isTerminal(ops::State::Running));
  CHECK(ops::isTerminal(ops::State::Succeeded) && ops::isTerminal(ops::State::Failed) &&
        ops::isTerminal(ops::State::Cancelled));
}

EDT_TEST(ops_non_terminal_in_creation_order) {
  ops::OperationStore st;
  ops::Operation& a = st.create(ops::Kind::Send, "ch-1", 0);
  ops::Operation& b = st.create(ops::Kind::Send, "ch-2", 0);
  ops::Operation& c = st.create(ops::Kind::ProjectSave, "", 0);
  st.setRunning(b, 1);
  st.finish(a, ops::State::Succeeded, 2, 2);
  const auto nt = st.nonTerminal();
  CHECK_EQ(nt.size(), size_t{2});
  CHECK(nt[0] == &b && nt[1] == &c);
}

EDT_TEST(ops_prune_by_retention_time) {
  ops::OperationStore st;  // 10 minutes
  const int64_t ret = ops::Limits().retentionUs;
  st.finish(st.create(ops::Kind::Send, "ch-1", 0), ops::State::Succeeded, 0, 1000);
  st.finish(st.create(ops::Kind::Send, "ch-1", 0), ops::State::Failed, 0, 5000);
  ops::Operation& live = st.create(ops::Kind::Send, "ch-1", 0);
  st.prune(1000 + ret / 2);
  CHECK(st.find("op-1") != nullptr);
  st.prune(1000 + ret + 1);
  CHECK(st.find("op-1") == nullptr);
  CHECK(st.find("op-2") != nullptr);
  st.prune(5000 + ret + 1);
  CHECK(st.find("op-2") == nullptr);
  st.prune(INT64_MAX / 2);
  CHECK(st.find("op-3") == &live);  // non-terminal operations are never pruned
}

EDT_TEST(ops_prune_keeps_the_newest_terminal_operations) {
  ops::Limits l;
  l.maxRetained = 3;
  ops::OperationStore st(l);
  for (int i = 0; i < 5; ++i)
    st.finish(st.create(ops::Kind::Modbus, "ch-1", 0), ops::State::Succeeded, 0, 100 + i);
  ops::Operation& live = st.create(ops::Kind::Modbus, "ch-1", 0);
  st.prune(200);
  CHECK(st.find("op-1") == nullptr);
  CHECK(st.find("op-2") == nullptr);
  CHECK(st.find("op-3") != nullptr && st.find("op-4") != nullptr && st.find("op-5") != nullptr);
  CHECK(st.find("op-6") == &live);

  ops::OperationStore defaults;  // at most 4096 by default
  for (int i = 0; i < 4100; ++i)
    defaults.finish(defaults.create(ops::Kind::Send, "ch-1", 0), ops::State::Succeeded, 0, 0);
  defaults.prune(0);
  CHECK(defaults.find("op-4") == nullptr);
  CHECK(defaults.find("op-5") != nullptr);
  CHECK(defaults.find("op-4100") != nullptr);
}

EDT_TEST(ops_json_shape) {
  ops::OperationStore st;
  ops::Operation& op = st.create(ops::Kind::Modbus, "ch-7", 1700000000000001);
  Json j = ops::toJson(op);
  CHECK_EQ(keysOf(j), (std::vector<std::string>{"id", "kind", "channelId", "state", "createdAtUs",
                                               "updatedAtUs", "bytesWritten", "result", "error"}));
  CHECK_EQ(j.at("id"), Json("op-1"));
  CHECK_EQ(j.at("kind"), Json("modbus"));
  CHECK_EQ(j.at("channelId"), Json("ch-7"));
  CHECK_EQ(j.at("state"), Json("queued"));
  CHECK_EQ(j.at("createdAtUs"), Json("1700000000000001"));  // decimal strings
  CHECK(j.at("bytesWritten").is_null() && j.at("result").is_null() && j.at("error").is_null());
  op.bytesWritten = 5;
  op.result = Json{{"requestedBytes", 5}, {"bytesWritten", 5}};
  ops::OpError e;
  e.code = "modbus_exception";
  e.message = "从站返回异常";
  e.extras["exceptionCode"] = 2;
  op.error = e;
  CHECK(st.finish(op, ops::State::Failed, 1700000000000002, 1));
  j = ops::toJson(op);
  CHECK_EQ(j.at("state"), Json("failed"));
  CHECK_EQ(j.at("updatedAtUs"), Json("1700000000000002"));
  CHECK_EQ(j.at("bytesWritten"), Json(5));
  CHECK_EQ(j.at("result").at("requestedBytes"), Json(5));
  CHECK_EQ(keysOf(j.at("error")), (std::vector<std::string>{"code", "message", "exceptionCode"}));
  CHECK_EQ(j.at("error").at("exceptionCode"), Json(2));
  CHECK(ops::toJson(st.create(ops::Kind::ProjectLoad, "", 0)).at("channelId").is_null());
}

EDT_TEST(ops_names) {
  const std::pair<ops::Kind, const char*> kinds[] = {
      {ops::Kind::Open, "open"},     {ops::Kind::Close, "close"},
      {ops::Kind::Send, "send"},     {ops::Kind::Modbus, "modbus"},
      {ops::Kind::ProjectLoad, "projectLoad"}, {ops::Kind::ProjectSave, "projectSave"}};
  for (const auto& [k, name] : kinds) CHECK_EQ(std::string(ops::toString(k)), std::string(name));
  const std::pair<ops::State, const char*> states[] = {
      {ops::State::Queued, "queued"},       {ops::State::Running, "running"},
      {ops::State::Succeeded, "succeeded"}, {ops::State::Failed, "failed"},
      {ops::State::Cancelled, "cancelled"}};
  for (const auto& [s, name] : states) CHECK_EQ(std::string(ops::toString(s)), std::string(name));
}

// ----------------------------------------------------------------- bytes ----

EDT_TEST(bytes_hex_parses_pairs_between_whitespace) {
  const std::pair<const char*, Bytes> ok[] = {
      {"00 FF41", {0x00, 0xFF, 0x41}},  {"0a0B", {0x0A, 0x0B}},
      {" \t\r\n01\n02 ", {0x01, 0x02}}, {"", {}},
      {"   ", {}},                      {"deadBEEF", {0xDE, 0xAD, 0xBE, 0xEF}}};
  for (const auto& [text, want] : ok) {
    const auto got = bytes::parseHex(text);
    CHECK(got.has_value());
    CHECK_EQ(*got, want);
  }
}

EDT_TEST(bytes_hex_rejects_bad_input_with_position) {
  for (const char* bad :
       {"0", "0 FF", "0FF", "0x01", "GG", "01 0", "01-02", "01\v02", "\xFF\xFF", "01,02"}) {
    std::string err;
    CHECK(!bytes::parseHex(bad, &err).has_value());
    CHECK(contains(err, "位置 "));
  }
  CHECK(!bytes::parseHex("zz").has_value());  // no error text requested
  std::string err;
  bytes::parseHex("0x01", &err);
  CHECK(contains(err, "位置 2 "));
  bytes::parseHex("00 0", &err);
  CHECK(contains(err, "位置 4 "));
  bytes::parseHex("0FF", &err);
  CHECK(contains(err, "位置 1 "));
}

EDT_TEST(bytes_hex_round_trip) {
  Bytes all(256);
  for (size_t i = 0; i < all.size(); ++i) all[i] = static_cast<uint8_t>(i);
  const std::string spaced = bytes::toHex(all);
  const std::string packed = bytes::toHex(all, false);
  CHECK_EQ(spaced.size(), size_t{256 * 3 - 1});
  CHECK_EQ(packed.size(), size_t{512});
  CHECK_EQ(spaced.substr(0, 11), std::string("00 01 02 03"));
  CHECK(endsWith(packed, "FDFEFF"));
  CHECK_EQ(bytes::parseHex(spaced).value_or(Bytes{}), all);
  CHECK_EQ(bytes::parseHex(packed).value_or(Bytes{}), all);
  CHECK_EQ(bytes::toHex(Bytes{0x01, 0x03, 0x0A}), std::string("01 03 0A"));
  CHECK_EQ(bytes::toHex(Bytes{}), std::string());
}

EDT_TEST(bytes_base64_rfc4648_vectors) {
  const std::pair<const char*, const char*> vectors[] = {
      {"", ""},         {"f", "Zg=="},         {"fo", "Zm8="},        {"foo", "Zm9v"},
      {"foob", "Zm9vYg=="}, {"fooba", "Zm9vYmE="}, {"foobar", "Zm9vYmFy"}};
  for (const auto& [plain, encoded] : vectors) {
    const Bytes raw(plain, plain + std::strlen(plain));
    CHECK_EQ(bytes::toBase64(raw), std::string(encoded));
    const auto back = bytes::parseBase64(encoded);
    CHECK(back.has_value());
    CHECK_EQ(*back, raw);
  }
  CHECK_EQ(bytes::toBase64(Bytes{0xFB, 0xFF}), std::string("+/8="));  // standard alphabet
}

EDT_TEST(bytes_base64_rejects_malformed_input) {
  const std::string withNul("Zm\0v", 4);
  for (const std::string& bad :
       {std::string("Zg="), std::string("QQ"), std::string("QR=="), std::string("QUJ="),
        std::string("Q==="), std::string("===="), std::string("QQ=A"), std::string("QQ==QQ=="),
        std::string("Q Q="), std::string("Zm9v\n"), std::string("-_-_"), withNul}) {
    std::string err;
    CHECK(!bytes::parseBase64(bad, &err).has_value());
    CHECK(!err.empty());
  }
  std::string err;
  bytes::parseBase64("Q Q=", &err);
  CHECK(contains(err, "位置 2 "));
  CHECK(bytes::parseBase64("").has_value() && bytes::parseBase64("")->empty());
}

EDT_TEST(bytes_base64_round_trip) {
  for (size_t n = 0; n <= 64; ++n) {
    Bytes raw(n);
    crypto::fill(raw.data(), raw.size());
    const std::string text = bytes::toBase64(raw);
    CHECK_EQ(text.size(), (n + 2) / 3 * 4);
    CHECK_EQ(bytes::parseBase64(text).value_or(Bytes{}), raw);
  }
}

// --------------------------------------------------------------- strings ----

EDT_TEST(strings_widen_and_narrow_round_trip) {
  const std::string zh = "\xE4\xB8\xAD\xE6\x96\x87";  // U+4E2D U+6587
  CHECK(str::widen(zh) == std::wstring(L"\x4E2D\x6587"));
  CHECK_EQ(str::narrow(L"\x4E2D\x6587"), zh);
  const std::string emoji = "\xF0\x9F\x98\x80";  // U+1F600, a surrogate pair in UTF-16
  const std::wstring pair = {wchar_t(0xD83D), wchar_t(0xDE00)};
  CHECK(str::widen(emoji) == pair);
  CHECK_EQ(str::narrow(pair), emoji);
  const std::string withNul("a\0b", 3);
  CHECK(str::widen(withNul) == std::wstring(L"a\0b", 3));
  CHECK_EQ(str::narrow(std::wstring(L"a\0b", 3)), withNul);
  CHECK(str::widen("").empty() && str::narrow(L"").empty());
}

EDT_TEST(strings_invalid_sequences_become_replacement_characters) {
  CHECK(str::widen("\xFF") == std::wstring(L"\xFFFD"));
  CHECK(str::widen("a\xFF" "b") == std::wstring(L"a\xFFFD" L"b"));
  const std::wstring overlong = str::widen("\xC0\x80");  // must not decode to NUL
  CHECK(overlong.find(L'\0') == std::wstring::npos);
  CHECK(overlong.find(L'\xFFFD') != std::wstring::npos);
  CHECK(str::widen("\xE4\xB8").find(L'\xFFFD') != std::wstring::npos);  // truncated
  CHECK(str::widen("\xED\xA0\x80").find(wchar_t(0xD800)) == std::wstring::npos);
  const std::string lone = str::narrow(std::wstring(1, wchar_t(0xD800)));
  CHECK(contains(lone, "\xEF\xBF\xBD"));
  CHECK(str::isValidUtf8(lone));
}

EDT_TEST(strings_utf8_validation) {
  for (const char* ok : {"", "ascii", "\xE4\xB8\xAD\xE6\x96\x87", "\xF0\x9F\x98\x80",
                         "\xF4\x8F\xBF\xBF", "\xED\x9F\xBF", "\xEE\x80\x80", "\xC2\x80",
                         "\xDF\xBF", "\xE0\xA0\x80"})
    CHECK(str::isValidUtf8(ok));
  for (const char* bad : {"\x80", "\xBF", "\xE4\xB8", "\xC0\x80", "\xC1\xBF", "\xE0\x80\x80",
                          "\xF0\x80\x80\x80", "\xED\xA0\x80", "\xED\xBF\xBF", "\xF4\x90\x80\x80",
                          "\xF8\x88\x80\x80\x80", "\xFE", "\xFF", "\xE4\x41\x41", "a\xC2"})
    CHECK(!str::isValidUtf8(bad));
  CHECK(str::isValidUtf8(std::string("a\0b", 3)));
  CHECK_EQ(str::utf8Length("\xE4\xB8\xAD\xE6\x96\x87" "a"), size_t{3});
  CHECK_EQ(str::utf8Length("\xF0\x9F\x98\x80"), size_t{1});
  CHECK_EQ(str::utf8Length(""), size_t{0});
}

EDT_TEST(strings_system_message_names_the_code) {
  for (unsigned long code : {2ul, 5ul, 10061ul, 0xDEADBEEFul}) {
    const std::string m = str::systemMessage(code);
    const std::string suffix = " (错误码 " + std::to_string(code) + ")";
    CHECK(endsWith(m, suffix));
    CHECK(m.size() > suffix.size());
    CHECK(str::isValidUtf8(m));
    const char last = m[m.size() - suffix.size() - 1];  // the text before is trimmed
    CHECK(last != '\r' && last != '\n' && last != ' ' && last != '.');
  }
}

// ---------------------------------------------------------------- crypto ----

EDT_TEST(crypto_sha256_vectors) {
  CHECK_EQ(hexOf(crypto::sha256("")),
           std::string("E3B0C44298FC1C149AFBF4C8996FB92427AE41E4649B934CA495991B7852B855"));
  CHECK_EQ(hexOf(crypto::sha256("abc")),
           std::string("BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD"));
  CHECK_EQ(hexOf(crypto::sha256("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")),
           std::string("248D6A61D20638B8E5C026930C3E6039A33CE45964FF2167F6ECEDD419DB06C1"));
  CHECK_EQ(hexOf(crypto::sha256(std::string(1000000, 'a'))),
           std::string("CDC76E5C9914FB9281A1C7E284D73E67F1809A48A497200E046D39CCC7112CD0"));
  CHECK_EQ(crypto::sha256("x").size(), size_t{32});
  CHECK(crypto::sha256(std::string("a\0b", 3)) != crypto::sha256("a"));  // hashes every byte
}

EDT_TEST(crypto_random_strings_have_the_documented_shape) {
  for (size_t n = 0; n <= 10; ++n) {
    const std::string s = crypto::randomBase64Url(n);
    CHECK_EQ(s.size(), (n * 4 + 2) / 3);
    CHECK(isBase64UrlText(s));
    CHECK_EQ(decodeBase64Url(s).value_or(Bytes(99)).size(), n);
  }
  const std::string hex = crypto::randomHex(16);
  CHECK_EQ(hex.size(), size_t{32});
  CHECK(std::all_of(hex.begin(), hex.end(),
                    [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }));
  CHECK(crypto::randomHex(16) != hex);
  CHECK_EQ(crypto::token().size(), size_t{43});
  std::set<std::string> tokens;
  for (int i = 0; i < 1000; ++i) tokens.insert(crypto::token());
  CHECK_EQ(tokens.size(), size_t{1000});
  std::set<uint64_t> values;
  for (int i = 0; i < 16; ++i) values.insert(crypto::randomU64());
  CHECK_EQ(values.size(), size_t{16});
}

EDT_TEST(crypto_fill_is_balanced_and_covers_large_buffers) {
  Bytes buf(8192, 0);
  crypto::fill(buf.data(), buf.size());
  int ones = 0;
  for (uint8_t b : buf)
    for (int k = 0; k < 8; ++k) ones += (b >> k) & 1;
  CHECK(ones >= 32000 && ones <= 33536);  // 65536 bits: mean 32768, six standard deviations
  Bytes big(size_t{3} << 19, 0);          // 1.5 MiB, more than one system call
  crypto::fill(big.data(), big.size());
  CHECK(std::count(big.begin(), big.begin() + (1 << 20), 0) < 8192);
  CHECK(std::count(big.begin() + (1 << 20), big.end(), 0) < 4096);
}

EDT_TEST(crypto_constant_time_equal) {
  CHECK(crypto::constantTimeEqual("", ""));
  CHECK(crypto::constantTimeEqual("abc", "abc"));
  CHECK(!crypto::constantTimeEqual("abc", "abd"));
  CHECK(!crypto::constantTimeEqual("abc", "ab"));
  CHECK(!crypto::constantTimeEqual("", "a"));
  CHECK(crypto::constantTimeEqual(std::string("a\0b", 3), std::string("a\0b", 3)));
  CHECK(!crypto::constantTimeEqual(std::string("a\0b", 3), std::string("a\0c", 3)));
  std::string a(256, '\0');
  crypto::fill(reinterpret_cast<uint8_t*>(&a[0]), a.size());
  std::string b = a;
  CHECK(crypto::constantTimeEqual(a, b));
  b.back() = static_cast<char>(b.back() ^ 0x01);
  CHECK(!crypto::constantTimeEqual(a, b));
  b = a;
  b.front() = static_cast<char>(b.front() ^ 0x80);
  CHECK(!crypto::constantTimeEqual(a, b));
}

EDT_TEST(crypto_is_thread_safe) {
  const std::string want = crypto::sha256("abc");
  std::atomic<int> wrong{0};
  std::mutex m;
  std::set<std::string> tokens;
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&] {
      for (int i = 0; i < 200; ++i) {
        if (crypto::sha256("abc") != want) ++wrong;
        const std::string tok = crypto::token();
        std::lock_guard<std::mutex> lock(m);
        tokens.insert(tok);
      }
    });
  }
  for (auto& th : threads) th.join();
  CHECK_EQ(wrong.load(), 0);
  CHECK_EQ(tokens.size(), size_t{800});
}

// ----------------------------------------------------------------- clock ----

EDT_TEST(clock_monotonic_never_goes_back) {
  int backwards = 0;
  int64_t prev = edt::clock::monotonicUs();
  for (int i = 0; i < 10000; ++i) {
    const int64_t now = edt::clock::monotonicUs();
    if (now < prev) ++backwards;
    prev = now;
  }
  CHECK_EQ(backwards, 0);
  const int64_t start = edt::clock::monotonicUs();
  sleepMs(50);
  const int64_t elapsed = edt::clock::monotonicUs() - start;
  CHECK(elapsed >= 40 * 1000);
  CHECK(elapsed < 5 * 1000 * 1000);
}

EDT_TEST(clock_wall_is_utc_microseconds_since_1970) {
  const int64_t sys = std::chrono::duration_cast<std::chrono::microseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
  const int64_t wall = edt::clock::wallUs();
  CHECK(wall - sys < 2 * 1000 * 1000 && sys - wall < 2 * 1000 * 1000);
  CHECK(wall > int64_t{1577836800} * 1000000);  // after 2020-01-01
}

// ------------------------------------------------------ gzip & embedded ----

EDT_TEST(gzip_crc32_and_decompress_validation) {
  const uint8_t checkVec[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
  CHECK_EQ(edt::gzip::crc32(checkVec, sizeof(checkVec)), uint32_t{0xCBF43926u});

  const uint8_t emptyGz[] = {0x1F, 0x8B, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03,
                             0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  const auto emptyOut = edt::gzip::decompress(emptyGz, sizeof(emptyGz));
  CHECK(emptyOut.has_value() && emptyOut->empty());

  uint8_t badMagic[sizeof(emptyGz)];
  std::memcpy(badMagic, emptyGz, sizeof(emptyGz));
  badMagic[0] = 0x00;
  CHECK(!edt::gzip::decompress(badMagic, sizeof(badMagic)).has_value());

  uint8_t badCrc[sizeof(emptyGz)];
  std::memcpy(badCrc, emptyGz, sizeof(emptyGz));
  badCrc[sizeof(badCrc) - 8] ^= 0x01;
  CHECK(!edt::gzip::decompress(badCrc, sizeof(badCrc)).has_value());

  CHECK(!edt::gzip::decompress(emptyGz, sizeof(emptyGz) - 1).has_value());

  const auto* idx = edt::assets::findWebAsset("index.html");
  CHECK(idx != nullptr && idx->gzData != nullptr && idx->gzSize > 0 && idx->rawSize > idx->gzSize);
  const auto idxRaw = edt::gzip::decompress(idx->gzData, idx->gzSize, idx->rawSize);
  CHECK(idxRaw.has_value() && idxRaw->size() == idx->rawSize);
  CHECK_EQ(edt::gzip::crc32(idxRaw->data(), idxRaw->size()), idx->crc32);
  CHECK(!edt::gzip::decompress(idx->gzData, idx->gzSize, idx->rawSize - 1).has_value());

  const auto* zlg = edt::assets::embeddedZlgCanDll();
  CHECK(zlg != nullptr && zlg->gzData != nullptr && zlg->rawSize > 0);
  const auto zlgRaw = edt::gzip::decompress(zlg->gzData, zlg->gzSize, zlg->rawSize);
  CHECK(zlgRaw.has_value() && zlgRaw->size() == zlg->rawSize);
  CHECK_EQ(edt::gzip::crc32(zlgRaw->data(), zlgRaw->size()), zlg->crc32);
  CHECK(zlgRaw->size() >= 2 && (*zlgRaw)[0] == 'M' && (*zlgRaw)[1] == 'Z');

  CHECK(edt::web::acceptsGzip("gzip, deflate, br"));
  CHECK(edt::web::acceptsGzip("br, GZIP;q=0.8"));
  CHECK(!edt::web::acceptsGzip("deflate, br"));
  CHECK(!edt::web::acceptsGzip("gzip;q=0, deflate"));
  CHECK(!edt::web::acceptsGzip("gzip; q=0.000"));
}

// --------------------------------------------------------- update checker ----

EDT_TEST(update_semver_parsing_and_comparison) {
  const auto v097 = update::parseSemVer("0.9.7");
  const auto v098 = update::parseSemVer("v0.9.8");
  const auto v010 = update::parseSemVer("V0.10.0");
  const auto v100 = update::parseSemVer("1.0.0+20261224");
  const auto vRc1 = update::parseSemVer("v0.9.8-rc.1");
  const auto vRc2 = update::parseSemVer("0.9.8-rc.2");
  const auto vRc10 = update::parseSemVer("0.9.8-rc.10");
  CHECK(v097 && v098 && v010 && v100 && vRc1 && vRc2 && vRc10);
  CHECK_EQ(v098->canonical(), std::string("0.9.8"));
  CHECK_EQ(v100->canonical(), std::string("1.0.0"));
  CHECK(update::compareSemVer(*v097, *v098) < 0);
  CHECK(update::compareSemVer(*v098, *v010) < 0);
  CHECK(update::compareSemVer(*v010, *v100) < 0);
  CHECK(update::compareSemVer(*vRc1, *v098) < 0);   // prerelease < stable
  CHECK(update::compareSemVer(*vRc1, *vRc2) < 0);
  CHECK(update::compareSemVer(*vRc2, *vRc10) < 0);  // numeric prerelease precedence
  CHECK_EQ(update::compareSemVer(*v098, *update::parseSemVer("0.9.8+abc")), 0);

  for (const char* bad : {"", "1", "1.2", "1.2.3.4", "01.2.3", "1.02.3", "v1.2.3-",
                          "1.2.-1", "1.2.a", "v1.2.3-rc..1", "1.2.3-bad$char"}) {
    CHECK(!update::parseSemVer(bad).has_value());
  }
}

EDT_TEST(update_github_json_and_redirect_parsing_and_url_security) {
  CHECK(update::isAllowedReleaseUrl(
      "https://github.com/hxhxhxhy1226/LinkScope/releases/tag/v0.9.8"));
  CHECK(!update::isAllowedReleaseUrl("http://github.com/hxhxhxhy1226/LinkScope/releases/latest"));
  CHECK(!update::isAllowedReleaseUrl("https://evil.example/hxhxhxhy1226/LinkScope/releases/latest"));
  CHECK(!update::isAllowedReleaseUrl("https://github.com/hxhxhxhy1226/LinkScope/../other"));
  CHECK(!update::isAllowedReleaseUrl("javascript:alert(1)"));

  const std::string payload = R"({
    "tag_name": "v0.9.9",
    "name": "LinkScope v0.9.9",
    "draft": false,
    "prerelease": false,
    "published_at": "2026-12-25T10:00:00Z",
    "html_url": "https://github.com/hxhxhxhy1226/LinkScope/releases/tag/v0.9.9",
    "body": "Line 1\r\nLine 2\r\n",
    "assets": [
      {
        "name": "EmbeddedDebugTerminal-0.9.9-win64.zip",
        "size": 1024000,
        "browser_download_url": "https://github.com/hxhxhxhy1226/LinkScope/releases/download/v0.9.9/EmbeddedDebugTerminal-0.9.9-win64.zip"
      },
      {
        "name": "LinkScope-0.9.9-win64.exe",
        "size": 1850000,
        "browser_download_url": "https://github.com/hxhxhxhy1226/LinkScope/releases/download/v0.9.9/LinkScope-0.9.9-win64.exe"
      }
    ]
  })";
  const auto parsed = update::parseGitHubReleaseJson(payload);
  CHECK(parsed.has_value());
  CHECK_EQ(parsed->version, std::string("0.9.9"));
  CHECK_EQ(parsed->tag, std::string("v0.9.9"));
  CHECK_EQ(parsed->downloadName, std::string("LinkScope-0.9.9-win64.exe"));
  CHECK_EQ(parsed->downloadSize, uint64_t{1850000});
  CHECK_EQ(parsed->notes, std::string("Line 1\nLine 2"));

  // Spoofed URLs must be rejected/sanitized.
  const std::string spoofed = R"({
    "tag_name": "v0.9.9",
    "html_url": "https://evil.example/phish",
    "assets": [{ "name": "LinkScope-0.9.9-win64.exe", "size": 100, "browser_download_url": "https://evil.example/malware.exe" }]
  })";
  const auto clean = update::parseGitHubReleaseJson(spoofed);
  CHECK(clean.has_value());
  CHECK(update::isAllowedReleaseUrl(clean->releaseUrl));
  CHECK(clean->downloadUrl.empty());

  // Draft & prerelease rejected.
  CHECK(!update::parseGitHubReleaseJson(R"({"tag_name":"v0.9.9","draft":true})").has_value());
  CHECK(!update::parseGitHubReleaseJson(R"({"tag_name":"v0.9.9","prerelease":true})").has_value());
  CHECK(!update::parseGitHubReleaseJson(R"({"tag_name":"v0.9.9-rc.1"})").has_value());

  // Redirect fallback parser.
  const auto redir = update::parseGitHubRedirectLocation(
      "https://github.com/hxhxhxhy1226/LinkScope/releases/tag/v0.10.1");
  CHECK(redir.has_value());
  CHECK_EQ(redir->version, std::string("0.10.1"));
  CHECK_EQ(redir->downloadName, std::string("LinkScope-0.10.1-win64.exe"));
  CHECK(update::isAllowedReleaseUrl(redir->downloadUrl));
  CHECK(!update::parseGitHubRedirectLocation("https://evil.example/releases/tag/v1.0.0").has_value());
}

EDT_TEST(update_checker_lifecycle_cache_prefs_and_dismiss) {
  wchar_t tmpBuf[MAX_PATH]{};
  const DWORD n = GetTempPathW(MAX_PATH, tmpBuf);
  CHECK(n > 0 && n < MAX_PATH);
  const std::wstring prefsFile =
      std::wstring(tmpBuf, n) + L"linkscope_update_test_" +
      std::to_wstring(GetCurrentProcessId()) + L"_" +
      std::to_wstring(edt::clock::monotonicUs()) + L".json";
  DeleteFileW(prefsFile.c_str());

  std::atomic<int> fetchCalls{0};
  std::atomic<int> callbackCalls{0};
  std::string mockVersion = "0.9.9";
  bool mockFail = false;

  const auto makeFetcher = [&]() -> update::Fetcher {
    return [&](const std::string&, const std::atomic<bool>&) {
      ++fetchCalls;
      update::FetchOutcome out;
      if (mockFail) {
        out.ok = false;
        out.error = "模拟离线错误";
        return out;
      }
      update::ReleaseInfo r;
      r.version = mockVersion;
      r.tag = "v" + mockVersion;
      r.name = "LinkScope " + r.tag;
      r.releaseUrl = "https://github.com/hxhxhxhy1226/LinkScope/releases/tag/" + r.tag;
      r.downloadUrl = "https://github.com/hxhxhxhy1226/LinkScope/releases/download/" + r.tag +
                      "/LinkScope-" + mockVersion + "-win64.exe";
      r.downloadName = "LinkScope-" + mockVersion + "-win64.exe";
      r.downloadSize = 1880000;
      r.notes = "更新内容";
      out.ok = true;
      out.release = std::move(r);
      return out;
    };
  };

  {
    update::Options opt;
    opt.currentVersion = "0.9.8";
    opt.persistPrefs = true;
    opt.prefsPath = prefsFile;
    opt.cacheTtlUs = 3600LL * 1000000;
    opt.fetcher = makeFetcher();
    opt.onChanged = [&](const update::UpdateSnapshot&) { ++callbackCalls; };
    update::UpdateChecker checker(std::move(opt));
    checker.startAutoCheck();
    const int64_t deadline = nowMs() + 2000;
    while (checker.snapshot().checking && nowMs() < deadline) sleepMs(10);
    const auto s1 = checker.snapshot();
    CHECK(!s1.checking);
    CHECK_EQ(s1.status, std::string("update_available"));
    CHECK(s1.updateAvailable);
    CHECK(!s1.dismissed);
    CHECK(s1.latest.has_value() && s1.latest->version == "0.9.9");
    CHECK_EQ(fetchCalls.load(), 1);
    CHECK(callbackCalls.load() >= 1);

    // Within TTL cache: triggerCheck(false) must not re-fetch; triggerCheck(true) must re-fetch.
    checker.triggerCheck(false);
    CHECK_EQ(fetchCalls.load(), 1);

    // Dismiss 0.9.9 -> dismissed becomes true; force-fetch 0.9.10 -> dismissed becomes false!
    const auto sDismiss = checker.dismissVersion("0.9.9");
    CHECK(sDismiss.dismissed);
    CHECK_EQ(sDismiss.ignoredVersion, std::string("0.9.9"));

    mockVersion = "0.9.10";
    checker.triggerCheck(true);
    const int64_t deadline2 = nowMs() + 2000;
    while (checker.snapshot().checking && nowMs() < deadline2) sleepMs(10);
    const auto s2 = checker.snapshot();
    CHECK_EQ(fetchCalls.load(), 2);
    CHECK(s2.updateAvailable);
    CHECK(!s2.dismissed);
    CHECK_EQ(s2.latest->version, std::string("0.9.10"));

    // Toggle autoCheck false and persist.
    const auto sOff = checker.setAutoCheck(false);
    CHECK(!sOff.autoCheck);
    checker.stop(2000);
  }

  // Reload prefs on an upgraded app (currentVersion == 0.9.10): must report up_to_date & respect autoCheck=false.
  {
    const int before = fetchCalls.load();
    update::Options opt;
    opt.currentVersion = "0.9.10";
    opt.persistPrefs = true;
    opt.prefsPath = prefsFile;
    opt.fetcher = makeFetcher();
    update::UpdateChecker checker(std::move(opt));
    const auto s = checker.snapshot();
    CHECK(!s.autoCheck);
    CHECK(!s.updateAvailable);
    CHECK_EQ(s.status, std::string("up_to_date"));
    checker.startAutoCheck();
    sleepMs(40);
    CHECK_EQ(fetchCalls.load(), before);  // autoCheck=false suppressed auto fetch

    // Manual check failure reports error cleanly.
    mockFail = true;
    checker.triggerCheck(true);
    const int64_t deadline = nowMs() + 2000;
    while (checker.snapshot().checking && nowMs() < deadline) sleepMs(10);
    const auto sErr = checker.snapshot();
    CHECK_EQ(sErr.status, std::string("error"));
    CHECK_EQ(sErr.error, std::string("模拟离线错误"));
    checker.stop(2000);
  }

  DeleteFileW(prefsFile.c_str());
}

EDT_TEST_MAIN()
