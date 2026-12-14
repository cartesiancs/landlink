#include "app/services/auto_reply_service.h"

#include <Arduino.h>
#include <esp_random.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include <cstring>

#include "features/auto_reply/auto_rule.h"
#include "features/auto_reply/command_match.h"
#include "features/auto_reply/reply_format.h"
#include "features/auto_reply/reply_guard.h"
#include "features/auto_reply/rule_store.h"
#include "features/auto_reply/wall_clock.h"
#include "features/mesh_chat/mesh_chat.h"
#include "features/mesh_identity/mesh_identity.h"
#include "features/ota/ota.h"
#include "features/pki_keystore/pki_keystore.h"
#include "hal/gps/gps.h"
#include "mesh/protocol/protocol.h"
#include "shared/config/node_mode.h"
#include "shared/config/position_source.h"
#include "shared/protocol/tlv_tags.h"
#include "shared/util/log.h"
#include "shared/util/tlv.h"
#include "transport/ble/gatt_server.h"
#include "transport/lora/mac.h"

namespace landlink::app::services::auto_reply {

namespace {
constexpr const char* kTag = "auto";

namespace ar = landlink::features::auto_reply;
namespace mt = landlink::mesh::meshtastic;
using landlink::proto::ErrorCode;
using landlink::proto::Opcode;
using landlink::proto::TlvTag;
using landlink::transport::ble::EvtClass;

// Above this much channel use an answer would only add to the congestion.
constexpr float kMaxChannelUtilPercent = 25.0f;
// The answer waits 1-3 s so it does not collide with the relays of the
// message it answers.
constexpr uint32_t kJitterMinMs = 1000;
constexpr uint32_t kJitterSpanMs = 2000;

struct Job {
    uint32_t src         = 0;
    uint32_t trigger_pkt = 0;
    uint16_t gen         = 0;
    uint8_t  slot        = 0;
    uint8_t  channel     = 0;
    uint8_t  flags       = 0;
};
static_assert(sizeof(Job) <= 16, "job stays small: it is copied on the RX task");
constexpr uint8_t kFlagChannel = 0x01;  // addressed by a channel mention
constexpr uint8_t kFlagPki     = 0x02;  // the trigger was a proven PKI DM

QueueHandle_t s_queue = nullptr;

// LoRa RX task, plus forget_slot() from the command tasks: under s_guard_mux.
portMUX_TYPE                                  s_guard_mux = portMUX_INITIALIZER_UNLOCKED;
ar::CooldownTable<16>                         s_cooldown;
ar::SlidingLimiter<ar::kRepliesPerMinute>     s_budget;

// AUTO_RULES_GET in progress: streamed by poll(). Set on the command tasks.
portMUX_TYPE s_stream_mux = portMUX_INITIALIZER_UNLOCKED;
bool    s_stream_active = false;
uint8_t s_stream_seq    = 0;
uint8_t s_stream_next   = 0;
uint8_t s_stream_sent   = 0;

bool s_logged_stack = false;

void put_u32_le(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

// One rule as TLVs: at most 3+3+34+3+3+152+34 = 232 B, under the 240 B EVT.
size_t build_rule_tlvs(uint8_t slot, const ar::Rule& r, uint8_t* buf, size_t cap) {
    landlink::TlvBuilder b(buf, cap);
    bool ok = b.put_u8(TlvTag::AUTO_RULE_ID, slot);
    ok = ok && b.put_u8(TlvTag::AUTO_ENABLED, r.enabled ? 1 : 0);
    ok = ok && b.put(TlvTag::AUTO_TRIGGER, reinterpret_cast<const uint8_t*>(r.trigger), r.trigger_len);
    ok = ok && b.put_u8(TlvTag::AUTO_ACTION, static_cast<uint8_t>(r.action));
    ok = ok && b.put_u8(TlvTag::AUTO_PERMISSION, static_cast<uint8_t>(r.permission));
    if (r.reply_len != 0) {
        ok = ok && b.put(TlvTag::AUTO_REPLY, reinterpret_cast<const uint8_t*>(r.reply), r.reply_len);
    }
    if (r.node_count != 0) {
        uint8_t ids[4 * ar::kMaxNodes];
        for (size_t i = 0; i < r.node_count; ++i) put_u32_le(ids + 4 * i, r.nodes[i]);
        ok = ok && b.put(TlvTag::AUTO_NODES, ids, static_cast<uint8_t>(4 * r.node_count));
    }
    return ok ? b.size() : 0;
}

void send_cfg_result(uint8_t seq, uint8_t rule_count) {
    uint32_t trusted[ar::kMaxTrusted];
    const size_t n = ar::store::trusted(trusted, ar::kMaxTrusted);
    uint8_t ids[4 * ar::kMaxTrusted];
    for (size_t i = 0; i < n; ++i) put_u32_le(ids + 4 * i, trusted[i]);
    uint8_t buf[3 + 2 + 4 * ar::kMaxTrusted + 4 + 3];
    landlink::TlvBuilder b(buf, sizeof(buf));
    b.put_u8(TlvTag::AUTO_RULE_COUNT, rule_count);
    b.put(TlvTag::AUTO_TRUSTED, ids, static_cast<uint8_t>(4 * n));
    b.put_u16(TlvTag::TZ_OFFSET_MIN,
              static_cast<uint16_t>(static_cast<int16_t>(ar::wall_clock::tz_offset())));
    b.put_u8(TlvTag::TIME_SOURCE, static_cast<uint8_t>(ar::wall_clock::source()));
    transport::ble::notify_evt(Opcode::AUTO_CFG_RESULT, seq, b.data(), b.size());
}

void send_rule_result(uint8_t seq, uint8_t slot, const ar::Rule& r) {
    uint8_t buf[240];
    const size_t n = build_rule_tlvs(slot, r, buf, sizeof(buf));
    if (n == 0) {
        LL_LOG_W(kTag, "rule %u does not fit an EVT", static_cast<unsigned>(slot));
        return;
    }
    transport::ble::notify_evt(Opcode::AUTO_RULE_RESULT, seq, buf, n);
}

void service_stream() {
    uint8_t seq = 0;
    uint8_t next = 0;
    portENTER_CRITICAL(&s_stream_mux);
    const bool active = s_stream_active;
    seq  = s_stream_seq;
    next = s_stream_next;
    portEXIT_CRITICAL(&s_stream_mux);
    if (!active) return;

    for (uint8_t slot = next; slot < ar::kMaxRules; ++slot) {
        ar::Rule r;
        if (!ar::store::get(slot, r)) continue;
        send_rule_result(seq, slot, r);
        portENTER_CRITICAL(&s_stream_mux);
        // A newer GET restarted the stream meanwhile: leave its cursor alone.
        if (s_stream_active && s_stream_seq == seq && s_stream_next == next) {
            s_stream_next = static_cast<uint8_t>(slot + 1);
            ++s_stream_sent;
        }
        portEXIT_CRITICAL(&s_stream_mux);
        return;  // one frame per pass
    }
    uint8_t sent = 0;
    portENTER_CRITICAL(&s_stream_mux);
    const bool still = s_stream_active && s_stream_seq == seq && s_stream_next == next;
    if (still) {
        sent = s_stream_sent;
        s_stream_active = false;
    }
    portEXIT_CRITICAL(&s_stream_mux);
    if (still) send_cfg_result(seq, sent);
}

size_t position_body(char* out, size_t cap) {
    const position_source::Settings settings =
        features::mesh_identity::get_position_source();
    const hal::gps::Fix fix = hal::gps::latest();
    position_source::GpsInput gps;
    gps.valid  = fix.valid;
    gps.lat_e7 = fix.lat_e7;
    gps.lon_e7 = fix.lon_e7;
    gps.alt_m  = fix.alt_m;
    const position_source::Resolved loc = position_source::resolve(settings, gps);
    ar::PositionInput in;
    in.has_loc = loc.has_loc;
    in.lat_e7  = loc.lat_e7;
    in.lon_e7  = loc.lon_e7;
    in.fixed   = settings.mode == position_source::Mode::Fixed;
    const uint32_t age_ms = hal::gps::fix_age_ms();
    in.has_age = !in.fixed && age_ms != UINT32_MAX;
    in.age_s   = age_ms / 1000;
    return ar::format_position(out, cap, in);
}

void emit_reply_sent(const Job& job, uint32_t dst, uint32_t pkt_id, bool pki,
                     const char* text, size_t text_len) {
    // 6+3+6+6+3+3 + 2+161 = 190 B, plus the 6 B RX_AGE_MS the queue appends.
    uint8_t buf[240];
    landlink::TlvBuilder b(buf, sizeof(buf));
    b.put_u32(TlvTag::NODE_DST, dst);
    b.put_u8(TlvTag::CHANNEL_INDEX, job.channel);
    b.put_u32(TlvTag::ACK_PKT_ID, pkt_id);
    b.put_u32(TlvTag::CHAT_REPLY_TO, job.trigger_pkt);
    b.put_u8(TlvTag::AUTO_RULE_ID, job.slot);
    if (pki) b.put_u8(TlvTag::CHAT_PKI_ENCRYPTED, 1);
    b.put(TlvTag::CHAT_TEXT, reinterpret_cast<const uint8_t*>(text), static_cast<uint8_t>(text_len));
    // Held for a disconnected host like a received chat (evt_queue.h).
    transport::ble::notify_evt_queued(Opcode::AUTO_REPLY_SENT, EvtClass::Chat, b.data(), b.size());
}

void run_job(const Job& job) {
    ar::Rule rule;
    uint16_t gen = 0;
    if (!ar::store::get(job.slot, rule, &gen) || gen != job.gen || !rule.enabled) {
        LL_LOG_I(kTag, "skip: rule %u changed", static_cast<unsigned>(job.slot));
        return;
    }
    if (features::ota::active()) {
        LL_LOG_I(kTag, "skip: OTA in progress");
        return;
    }
    const float util = transport::lora::mac::channel_util_percent();
    if (util > kMaxChannelUtilPercent) {
        LL_LOG_I(kTag, "skip: channel use %d%%", static_cast<int>(util));
        return;
    }

    char body[ar::kMaxMessageBytes];
    size_t body_len = 0;
    switch (rule.action) {
    case ar::Action::ReplyText:
        std::memcpy(body, rule.reply, rule.reply_len);
        body_len = rule.reply_len;
        break;
    case ar::Action::ReplyTime: {
        uint64_t now_ms = 0;
        const bool has = ar::wall_clock::now(now_ms);
        body_len = ar::format_time(body, sizeof(body), has, now_ms, ar::wall_clock::tz_offset());
        break;
    }
    case ar::Action::ReplyPosition:
        body_len = position_body(body, sizeof(body));
        break;
    }
    if (body_len == 0) return;

    const bool channel = (job.flags & kFlagChannel) != 0;
    char text[ar::kMaxMessageBytes];
    const size_t text_len = ar::compose(text, channel, job.src, body, body_len);
    const uint32_t dst = channel ? mt::kBroadcastAddr : job.src;

    features::mesh_chat::ChatMeta meta;
    meta.reply_id    = job.trigger_pkt;
    // Restricted rules only ever answer proven PKI DMs, and only over PKI.
    meta.require_pki = ar::is_restricted(rule.permission);
    uint32_t not_before = millis() + kJitterMinMs + (esp_random() % kJitterSpanMs);
    if (not_before == 0) not_before = 1;
    meta.not_before_ms = not_before;

    uint32_t pkt_id = 0;
    const bool ok = features::mesh_chat::send_chat(job.channel, dst, text, text_len, &pkt_id, meta);
    // A DM rides PKI when the recipient's key is cached (send_chat prefers
    // it); a channel reply never does.
    uint8_t key[32];
    const bool pki = !channel && (meta.require_pki || features::pki_keystore::lookup(dst, key));
    LL_LOG_I(kTag, "reply rule=%u src=%08x trig=%u -> pkt=%u ch=%u %s pki=%d len=%u tx=%d",
             static_cast<unsigned>(job.slot), static_cast<unsigned>(job.src),
             static_cast<unsigned>(job.trigger_pkt), static_cast<unsigned>(pkt_id),
             static_cast<unsigned>(job.channel), channel ? "channel" : "dm",
             pki ? 1 : 0, static_cast<unsigned>(text_len), ok ? 1 : 0);
    if (!s_logged_stack) {
        s_logged_stack = true;
        LL_LOG_I(kTag, "app_fsm stack free %u B",
                 static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
    }
    if (ok) emit_reply_sent(job, dst, pkt_id, pki, text, text_len);
}

bool read_u8(landlink::TlvReader& r, TlvTag tag, uint8_t& out) {
    landlink::Tlv t;
    if (!r.find(tag, t) || t.len != 1) return false;
    out = t.data[0];
    return true;
}
} // namespace

void init() {
    ar::store::init();
    ar::wall_clock::init();
    if (s_queue == nullptr) s_queue = xQueueCreate(4, sizeof(Job));
    if (s_queue == nullptr) LL_LOG_W(kTag, "no queue: mention commands off");
}

void on_chat(uint8_t channel_index,
             const mt::Header& h,
             const mt::DataMessage& data,
             const mt::RxContext& ctx) {
    if (s_queue == nullptr || data.payload == nullptr || data.payload_len == 0) return;
    const bool has_reply = data.has_reply_id && data.reply_id != 0;
    const bool emoji     = data.has_emoji && data.emoji != 0;
    if (!ar::may_trigger(has_reply, emoji, h.via_mqtt)) return;

    ar::Inbound in;
    in.self_id    = mesh::protocol::meshtastic_router().self_id();
    in.src        = h.src;
    in.dst        = h.dst;
    in.pki_proven = ctx.pki_encrypted && ctx.has_sender_pub;
    const ar::Addressed how = ar::addressed(in, data.payload, data.payload_len);
    if (how == ar::Addressed::No) return;

    char norm[ar::kNormCap];
    size_t norm_len = 0;
    if (!ar::normalize(data.payload, data.payload_len, norm, norm_len) || norm_len == 0) return;
    ar::store::Hit hit;
    const ar::store::Find found = ar::store::find(norm, norm_len, how, in, hit);
    if (found == ar::store::Find::None) return;
    if (found == ar::store::Find::Denied) {
        LL_LOG_I(kTag, "denied src=%08x %s pki=%d", static_cast<unsigned>(h.src),
                 how == ar::Addressed::Channel ? "channel" : "dm", in.pki_proven ? 1 : 0);
        return;
    }
    if (!node_mode::can_transmit()) {
        LL_LOG_I(kTag, "skip: receive-only node");
        return;
    }
    const uint32_t now = millis();
    bool cooled = false;
    bool budget = false;
    portENTER_CRITICAL(&s_guard_mux);
    cooled = s_cooldown.allow(hit.slot, h.src, now, ar::kCooldownMs);
    budget = cooled && s_budget.allow(now, ar::kBudgetWindowMs);
    portEXIT_CRITICAL(&s_guard_mux);
    if (!cooled || !budget) {
        LL_LOG_I(kTag, "skip: %s rule=%u src=%08x", cooled ? "minute limit" : "cooldown",
                 static_cast<unsigned>(hit.slot), static_cast<unsigned>(h.src));
        return;
    }

    Job job;
    job.src         = h.src;
    job.trigger_pkt = h.pkt_id;
    job.gen         = hit.gen;
    job.slot        = hit.slot;
    job.channel     = channel_index;
    job.flags       = static_cast<uint8_t>((how == ar::Addressed::Channel ? kFlagChannel : 0) |
                                           (in.pki_proven ? kFlagPki : 0));
    if (xQueueSend(s_queue, &job, 0) != pdTRUE) {
        LL_LOG_W(kTag, "queue full, dropped rule=%u", static_cast<unsigned>(hit.slot));
        return;
    }
    LL_LOG_I(kTag, "match rule=%u src=%08x pkt=%u %s", static_cast<unsigned>(hit.slot),
             static_cast<unsigned>(h.src), static_cast<unsigned>(h.pkt_id),
             how == ar::Addressed::Channel ? "channel" : "dm");
}

void poll() {
    if (s_queue != nullptr) {
        Job job;
        if (xQueueReceive(s_queue, &job, 0) == pdTRUE) run_job(job);
    }
    service_stream();
}

ErrorCode handle_rules_get(uint8_t seq) {
    portENTER_CRITICAL(&s_stream_mux);
    s_stream_active = true;
    s_stream_seq    = seq;
    s_stream_next   = 0;
    s_stream_sent   = 0;
    portEXIT_CRITICAL(&s_stream_mux);
    return ErrorCode::OK;
}

ErrorCode handle_rule_set(uint8_t seq, const uint8_t* payload, size_t len) {
    landlink::TlvReader r(payload, len);
    landlink::Tlv t;
    uint8_t slot = ar::store::kNewSlot;
    if (r.find(TlvTag::AUTO_RULE_ID, t)) {
        if (t.len != 1 || t.data[0] >= ar::kMaxRules) return ErrorCode::BAD_ARG;
        slot = t.data[0];
    }

    ar::Rule rule;
    if (!r.find(TlvTag::AUTO_TRIGGER, t) || !ar::set_trigger(rule, t.data, t.len)) {
        return ErrorCode::BAD_ARG;
    }
    uint8_t raw = 0;
    if (!read_u8(r, TlvTag::AUTO_ACTION, raw) || !ar::is_valid_action(raw)) return ErrorCode::BAD_ARG;
    rule.action = static_cast<ar::Action>(raw);
    if (!read_u8(r, TlvTag::AUTO_PERMISSION, raw) || !ar::is_valid_permission(raw)) {
        return ErrorCode::BAD_ARG;
    }
    rule.permission = static_cast<ar::Permission>(raw);
    if (r.find(TlvTag::AUTO_ENABLED, t)) {
        if (t.len != 1 || t.data[0] > 1) return ErrorCode::BAD_ARG;
        rule.enabled = t.data[0] == 1;
    }
    // Reply text and nodes only count where the action / permission uses
    // them; anything else sent along is ignored.
    if (rule.action == ar::Action::ReplyText) {
        if (!r.find(TlvTag::AUTO_REPLY, t) || !ar::set_reply(rule, t.data, t.len)) {
            return ErrorCode::BAD_ARG;
        }
    }
    if (rule.permission == ar::Permission::Selected) {
        if (!r.find(TlvTag::AUTO_NODES, t) || t.len == 0 ||
            !ar::set_nodes(rule.nodes, rule.node_count, ar::kMaxNodes, t.data, t.len)) {
            return ErrorCode::BAD_ARG;
        }
    }

    uint8_t stored = 0;
    const ErrorCode err = ar::store::put(slot, rule, stored);
    if (err != ErrorCode::OK) return err;
    portENTER_CRITICAL(&s_guard_mux);
    s_cooldown.forget_slot(stored);
    portEXIT_CRITICAL(&s_guard_mux);
    LL_LOG_I(kTag, "rule %u saved: action=%u permission=%u enabled=%d",
             static_cast<unsigned>(stored), static_cast<unsigned>(rule.action),
             static_cast<unsigned>(rule.permission), rule.enabled ? 1 : 0);
    ar::Rule back;
    if (ar::store::get(stored, back)) send_rule_result(seq, stored, back);
    return ErrorCode::OK;
}

ErrorCode handle_rule_delete(uint8_t seq, const uint8_t* payload, size_t len) {
    landlink::TlvReader r(payload, len);
    uint8_t slot = 0;
    if (!read_u8(r, TlvTag::AUTO_RULE_ID, slot)) return ErrorCode::BAD_ARG;
    const ErrorCode err = ar::store::remove(slot);
    if (err != ErrorCode::OK) return err;
    portENTER_CRITICAL(&s_guard_mux);
    s_cooldown.forget_slot(slot);
    portEXIT_CRITICAL(&s_guard_mux);
    LL_LOG_I(kTag, "rule %u deleted", static_cast<unsigned>(slot));
    uint8_t buf[3];
    landlink::TlvBuilder b(buf, sizeof(buf));
    b.put_u8(TlvTag::AUTO_RULE_ID, slot);
    transport::ble::notify_evt(Opcode::AUTO_RULE_RESULT, seq, b.data(), b.size());
    return ErrorCode::OK;
}

ErrorCode handle_trusted_set(uint8_t seq, const uint8_t* payload, size_t len) {
    landlink::TlvReader r(payload, len);
    landlink::Tlv t;
    if (!r.find(TlvTag::AUTO_TRUSTED, t)) return ErrorCode::BAD_ARG;
    uint32_t ids[ar::kMaxTrusted] = {};
    uint8_t count = 0;
    if (!ar::set_nodes(ids, count, ar::kMaxTrusted, t.data, t.len)) return ErrorCode::BAD_ARG;
    const ErrorCode err = ar::store::set_trusted(ids, count);
    if (err != ErrorCode::OK) return err;
    LL_LOG_I(kTag, "trusted list: %u nodes", static_cast<unsigned>(count));
    send_cfg_result(seq, static_cast<uint8_t>(ar::store::count()));
    return ErrorCode::OK;
}

ErrorCode handle_time_set(uint8_t seq, const uint8_t* payload, size_t len) {
    landlink::TlvReader r(payload, len);
    landlink::Tlv t;
    bool any = false;
    if (r.find(TlvTag::TZ_OFFSET_MIN, t)) {
        if (t.len != 2) return ErrorCode::BAD_ARG;
        const auto minutes = static_cast<int16_t>(
            static_cast<uint16_t>(t.data[0]) | (static_cast<uint16_t>(t.data[1]) << 8));
        const ErrorCode err = ar::wall_clock::set_tz_offset(minutes);
        if (err != ErrorCode::OK) return err;
        any = true;
    }
    if (r.find(TlvTag::TIMESTAMP_MS, t)) {
        if (t.len != 8) return ErrorCode::BAD_ARG;
        uint64_t ms = 0;
        for (int i = 7; i >= 0; --i) ms = (ms << 8) | t.data[i];
        if (!ar::wall_clock::set_host_time(ms)) return ErrorCode::BAD_ARG;
        any = true;
    }
    if (!any) return ErrorCode::BAD_ARG;
    send_cfg_result(seq, static_cast<uint8_t>(ar::store::count()));
    return ErrorCode::OK;
}

} // namespace landlink::app::services::auto_reply
