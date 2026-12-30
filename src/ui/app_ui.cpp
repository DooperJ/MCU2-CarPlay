#include "ui/app_ui.h"

#include "ui/theme.h"
#include "common/display_layout.h"
#include "common/log.h"

#include <algorithm>
#include <cmath>
#include <optional>

#ifndef CARPLAY_VERSION
#define CARPLAY_VERSION "dev"
#endif

namespace carplay {

namespace {
constexpr uint64_t kConnectTimeoutMs = 45000; // "connecting" this long is shown as a failure
constexpr uint64_t kReplugGraceMs = 10000;    // phone away this long while applying = unplugged
constexpr uint64_t kConfirmMs = 4000;
constexpr uint64_t kNoticeMs = 3500;
constexpr uint64_t kSwitchingMs = 25000; // the same for the car's Wi-Fi
constexpr uint64_t kCallingMs = 60000; // no news of the call for so long: the button is back
constexpr uint64_t kAlertMs = 12000;
constexpr uint64_t kResizeSettleMs = 120;
constexpr float kOpenMs = 240, kCloseMs = 200;
constexpr float kDragSlop = 14;

using namespace theme;

std::string car_name(const WirelessStatus& s) { return s.car_name.empty() ? "Tesla Model 3" : s.car_name; }

std::string phone_key(const PairedPhone& p) { return p.wired_id + "|" + p.wireless_id; }

// The iPhone's pairings that may go. Not what is in use: it would not take effect before the end.
struct Forgettable {
    bool wired = false, wireless = false;
};
Forgettable forgettable(const PairedPhone& p, const std::string& wired_in_use, const std::string& wireless_in_use) {
    return {!p.wired_id.empty() && p.wired_id != wired_in_use,
            !p.wireless_id.empty() && p.wireless_id != wireless_in_use};
}

// Greedy wrap for Chinese text; prefers to break after punctuation.
std::vector<std::string> wrap(Font& f, const std::string& s, float size, float max_w) {
    std::vector<std::string> lines;
    std::string rest = s;
    while (!rest.empty() && f.measure(rest, size) > max_w) {
        size_t cut = 0, good = 0;
        for (size_t i = 0; i < rest.size();) {
            size_t n = 1;
            while (i + n < rest.size() && (static_cast<unsigned char>(rest[i + n]) & 0xC0) == 0x80) ++n;
            if (f.measure(rest.substr(0, i + n), size) > max_w) break;
            i += n;
            cut = i;
            const std::string ch = rest.substr(i - n, n);
            if (ch == "，" || ch == "；" || ch == "。" || ch == " ") good = i;
        }
        if (cut == 0) break;
        const size_t at = good ? good : cut;
        lines.push_back(rest.substr(0, at));
        rest = rest.substr(at);
    }
    if (!rest.empty()) lines.push_back(rest);
    return lines;
}

// iPhones name themselves "Dad’s iPhone"; Chinese fonts draw that apostrophe full width.
std::string display_name(const std::string& name) {
    if (name.empty()) return "iPhone";
    std::string out = name;
    const std::string curly = "’";
    for (size_t i; (i = out.find(curly)) != std::string::npos;) out.replace(i, curly.size(), "'");
    return out;
}

float ease_out(float t) {
    const float k = 1.0f - t;
    return 1.0f - k * k * k;
}

void draw_sliders_icon(Canvas& c, float cx, float cy, float size, Color col, Color knob_bg) {
    const float h = size / 2, w = size * 0.10f, r = size * 0.15f;
    const float ys[2] = {cy - size * 0.24f, cy + size * 0.24f};
    const float ks[2] = {cx + size * 0.18f, cx - size * 0.18f};
    for (int i = 0; i < 2; ++i) {
        c.line(cx - h, ys[i], cx + h, ys[i], w, col);
        c.circle(ks[i], ys[i], r + w * 0.6f, knob_bg);
        c.circle(ks[i], ys[i], r, col);
    }
}
} // namespace

AppUi::AppUi(std::string font_path, UiActions actions) : actions_(std::move(actions)) {
    font_.load(font_path);
}

// --- State ------------------------------------------------------------------------------------

void AppUi::set_saved_settings(const Settings& s) {
    std::lock_guard<std::mutex> lk(mu_);
    saved_ = s;
    draft_ = s;
}

void AppUi::set_fullscreen(bool full) {
    std::lock_guard<std::mutex> lk(mu_);
    saved_.fullscreen = draft_.fullscreen = full;
}

bool AppUi::can_go_fullscreen() const {
    std::lock_guard<std::mutex> lk(mu_);
    return saved_.fullscreen_on && full_available_;
}

void AppUi::set_fullscreen_available(bool on) {
    std::lock_guard<std::mutex> lk(mu_);
    full_available_ = on;
}

void AppUi::set_problems(std::vector<Problem> problems) {
    std::lock_guard<std::mutex> lk(mu_);
    problems_ = std::move(problems);
}

void AppUi::set_phase(LinkPhase p) {
    std::lock_guard<std::mutex> lk(mu_);
    phase_ = p;
    phase_since_ = now_ms();
}

void AppUi::set_blocked_phone(std::string name) {
    std::lock_guard<std::mutex> lk(mu_);
    blocked_phone_ = std::move(name);
}

void AppUi::set_car_name(std::string name) {
    std::lock_guard<std::mutex> lk(mu_);
    car_name_ = std::move(name);
}

void AppUi::show_alert(std::string text) {
    std::lock_guard<std::mutex> lk(mu_);
    alert_ = std::move(text);
    alert_until_ = now_ms() + kAlertMs;
}

void AppUi::set_slow_wifi(int time) {
    std::lock_guard<std::mutex> lk(mu_);
    slow_wifi_ = time;
}

void AppUi::set_wireless(const WirelessStatus& s) {
    std::lock_guard<std::mutex> lk(mu_);
    const bool pairing_over = wireless_.phase == WirelessPhase::Pairing && s.phase != WirelessPhase::Pairing;
    // Only what the page or the drawer does not say anyway.
    if (pairing_over && s.issue == WirelessIssue::Bluetooth) {
        notice_ = "蓝牙服务没有响应，请稍后再试";
        notice_until_ = now_ms() + kNoticeMs;
    }
    if (s.phase != WirelessPhase::Waiting) calling_ = false;
    if (s.issue != WirelessIssue::WifiOff) switching_until_ = 0;
    wireless_ = s;
}

void AppUi::wifi_stays_off() {
    std::lock_guard<std::mutex> lk(mu_);
    if (std::exchange(switching_until_, 0) == 0) return;
    notice_ = "没能打开，请在车机的设置里打开 Wi-Fi";
    notice_until_ = now_ms() + 2 * kNoticeMs;
}

void AppUi::call_unanswered() {
    std::lock_guard<std::mutex> lk(mu_);
    if (!std::exchange(calling_, false)) return;
    notice_ = "没有找到手机，请确认手机蓝牙已打开";
    notice_until_ = now_ms() + 2 * kNoticeMs;
}

void AppUi::set_phones(std::vector<PairedPhone> phones, std::string wired_in_use, std::string wireless_in_use) {
    std::lock_guard<std::mutex> lk(mu_);
    phones_ = std::move(phones);
    wired_in_use_ = std::move(wired_in_use);
    wireless_in_use_ = std::move(wireless_in_use);
    for (const auto& p : phones_) if (!p.wireless_id.empty()) guide_open_ = false;
}

void AppUi::set_session(bool active, const std::string& phone_name, int fps, LinkKind link) {
    std::lock_guard<std::mutex> lk(mu_);
    session_active_ = active;
    session_link_ = active ? link : LinkKind::None;
    session_phone_ = phone_name;
    session_fps_ = fps;
    if (!active) {
        session_codec_.clear();
        in_call_ = false;
    }
}

void AppUi::set_video_info(const std::string& codec) {
    std::lock_guard<std::mutex> lk(mu_);
    session_codec_ = codec;
}

void AppUi::set_in_call(bool in_call) {
    std::lock_guard<std::mutex> lk(mu_);
    in_call_ = in_call;
}

void AppUi::show_notice(std::string text) {
    std::lock_guard<std::mutex> lk(mu_);
    notice_ = std::move(text);
    notice_until_ = now_ms() + kNoticeMs;
}

void AppUi::open_panel() {
    std::lock_guard<std::mutex> lk(mu_);
    if (panel_open_) return;
    open_locked();
    touching_ = dragging_ = false;
    pressed_ = Hit::None;
}

void AppUi::open_locked() {
    panel_open_ = true;
    draft_ = saved_;
    scroll_ = 0;
    status_open_ = false;
    expanded_.clear();
    confirm_ = Hit::None;
    notice_.clear();
    // Over a picture it is mostly the picture that is wanted different; without one, a connection.
    tab_ = reset_feedback_locked() ? Tab::More : session_active_ ? Tab::Picture : Tab::Connection;
}

void AppUi::feedback_done(const FeedbackResult& r) {
    std::lock_guard<std::mutex> lk(mu_);
    if (report_ != Report::Sending) return;
    report_ = r.ok ? Report::Taken : Report::Failed;
    report_result_ = r;
    feedback_seen_ = panel_open_ && tab_ == Tab::More;
}

// The drawer opens: a report on its way, and an answer nobody has seen, stay.
void AppUi::set_update(const UpdateState& s) {
    std::lock_guard<std::mutex> lk(mu_);
    update_ = s;
}

bool AppUi::reset_feedback_locked() {
    if (report_ == Report::Sending) return false;
    if (report_ != Report::Choosing && !feedback_seen_) { // show it now
        feedback_seen_ = true;
        return true;
    }
    feedback_kind_ = -1;
    report_ = Report::Choosing;
    return false;
}

void AppUi::close_panel() {
    std::lock_guard<std::mutex> lk(mu_);
    close_locked();
}

void AppUi::close_locked() {
    panel_open_ = false;
    pressed_ = Hit::None;
    dragging_ = false;
    guide_open_ = false;
}

bool AppUi::wants_touch() const {
    std::lock_guard<std::mutex> lk(mu_);
    return panel_open_ || page_visible_;
}

bool AppUi::on_note(const HidTouchContact& c) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (note_rect_.w <= 0 || win_w_ <= 0) return false;
    const PixelSize va = view_area_size(view_area_for_window(win_w_, win_h_));
    return note_rect_.contains(c.x * static_cast<float>(win_w_) / va.w, c.y * static_cast<float>(win_h_) / va.h);
}

bool AppUi::has_alert(uint64_t now) const {
    std::lock_guard<std::mutex> lk(mu_);
    return (!alert_.empty() && now < alert_until_) || shows_note_locked(now);
}

AppUi::Page AppUi::current_page_locked(uint64_t now) const {
    const uint64_t age = now > phase_since_ ? now - phase_since_ : 0;
    if (!problems_.empty() && problems_.front().blocks) return Page::Problem;
    if (wireless_.phase == WirelessPhase::Pairing) return Page::WirelessPairing;
    // The cable has the say, except where it waits for the user or got stuck.
    const bool cable_stuck = phase_ == LinkPhase::WaitingUsb || phase_ == LinkPhase::WaitingTrust ||
                             phase_ == LinkPhase::Failed || phase_ == LinkPhase::Blocked || age >= kConnectTimeoutMs;
    if (cable_stuck && wireless_.phase == WirelessPhase::Connecting) {
        return applying_ ? Page::Applying : Page::WirelessConnecting;
    }
    switch (phase_) {
        case LinkPhase::WaitingTrust: return Page::WaitingTrust;
        case LinkPhase::Failed: return Page::Failed;
        case LinkPhase::Blocked: return Page::FactoryPaired;
        case LinkPhase::WaitingUsb:
            // Calling a phone back over the air takes longer than the cable's restart.
            if (applying_ && (age < kReplugGraceMs || applying_link_ == LinkKind::Wireless)) return Page::Applying;
            switch (wireless_.phase) {
                case WirelessPhase::NoPhone: return Page::WirelessNoPhone;
                case WirelessPhase::Unavailable:
                    if (wireless_.issue == WirelessIssue::BluetoothStarting) return Page::WaitingBluetooth;
                    return wireless_.issue == WirelessIssue::FactoryPairing ? Page::FactoryPaired : Page::WirelessUnavailable;
                case WirelessPhase::Off: return Page::WaitingUsb;
                default: return Page::WaitingAny;
            }
        case LinkPhase::Connecting:
            if (age >= kConnectTimeoutMs) return Page::Failed;
            return applying_ ? Page::Applying : Page::Connecting;
    }
    return Page::WaitingUsb;
}

bool AppUi::interrupts_locked() const {
    return draft_.needs_reconnect(saved_) ||
           (session_link_ == LinkKind::Wireless && draft_.connection == ConnectionMode::WiredOnly);
}

std::string AppUi::hint_locked(uint64_t now) const {
    if (!notice_.empty() && now < notice_until_) return notice_;
    if (draft_ == saved_) return {};
    if (!interrupts_locked()) return "立即生效，不中断连接";
    if (in_call_) return "通话中，挂断后再应用";
    if (session_link_ == LinkKind::Wireless && draft_.connection == ConnectionMode::WiredOnly) {
        return "会断开现在的无线连接";
    }
    if (phone_connected_locked()) return "画面和声音会短暂中断";
    return "下次连接手机时生效";
}

// --- Touch ------------------------------------------------------------------------------------

const AppUi::HitBox* AppUi::find_hit_locked(float x, float y) const {
    static const HitBox kOutside{{}, Hit::Done, 1, false};
    static const HitBox kNote{{}, Hit::CloseNote, 0, false};
    if (!panel_open_) {
        if (note_rect_.w > 0 && note_rect_.contains(x, y)) return &kNote;
        if (page_visible_) for (const auto& h : page_hits_) if (h.rect.contains(x, y)) return &h;
        return nullptr;
    }
    if (!panel_rect_.contains(x, y)) return x < panel_rect_.x ? &kOutside : nullptr;
    const float lx = x - panel_rect_.x, ly = y - panel_rect_.y;
    for (const auto& h : panel_hits_) {
        if (h.scrolls && !body_rect_.contains(lx, ly)) continue;
        if (h.rect.contains(lx, ly)) return &h;
    }
    return nullptr;
}

void AppUi::press_locked(float x, float y) {
    touching_ = true;
    dragging_ = false;
    down_x_ = last_x_ = x;
    down_y_ = last_y_ = y;
    scroll_at_down_ = scroll_;
    const HitBox* h = find_hit_locked(x, y);
    pressed_ = h ? h->id : Hit::None;
    pressed_index_ = h ? h->index : 0;
}

void AppUi::move_locked(float x, float y) {
    last_x_ = x;
    last_y_ = y;
    const float max_scroll = std::max(0.0f, content_h_ - body_rect_.h);
    if (!dragging_ && panel_open_ && max_scroll > 0 && std::fabs(y - down_y_) > kDragSlop &&
        body_rect_.contains(down_x_ - panel_rect_.x, down_y_ - panel_rect_.y)) {
        dragging_ = true;
        pressed_ = Hit::None;
    }
    if (dragging_) scroll_ = std::clamp(scroll_at_down_ + down_y_ - y, 0.0f, max_scroll);
}

void AppUi::on_touch(const std::vector<HidTouchContact>& contacts) {
    enum class Todo { None, Apply, Forget, Pair, Connect, WifiOn, Layout, Feedback, Update, CheckUpdate } todo = Todo::None;
    bool full_on = false, full = false;
    Settings apply_settings;
    PairedPhone forget;
    bool pair_on = false, at_once = false;
    std::string feedback;
    {
        std::lock_guard<std::mutex> lk(mu_);
        int down = 0;
        for (const auto& c : contacts) down += c.down ? 1 : 0;
        if (contacts.empty() || down > 1 || win_w_ <= 0) {
            // Cancelled, or a second finger joined: not a tap any more.
            pressed_ = Hit::None;
            dragging_ = false;
            touching_ = !contacts.empty();
            return;
        }
        const PixelSize va = view_area_size(view_area_for_window(win_w_, win_h_));
        const float x = contacts[0].x * static_cast<float>(win_w_) / va.w;
        const float y = contacts[0].y * static_cast<float>(win_h_) / va.h;
        if (down == 1 && !touching_) {
            press_locked(x, y);
            return;
        }
        move_locked(x, y);
        if (down == 1) return;

        touching_ = false;
        const bool was_drag = dragging_;
        const Hit pressed = pressed_;
        const int index = pressed_index_;
        dragging_ = false;
        pressed_ = Hit::None;
        const HitBox* h = find_hit_locked(x, y);
        if (was_drag || !h || h->id != pressed || h->index != index) return;

        const uint64_t now = now_ms();
        const bool forgets = pressed == Hit::ForgetWired || pressed == Hit::ForgetWireless || pressed == Hit::ForgetAll;
        if (!forgets) confirm_ = Hit::None;
        switch (pressed) {
            case Hit::None: break;
            case Hit::OpenSettings: open_locked(); break;
            case Hit::Tab:
                if (tab_ == static_cast<Tab>(index)) break;
                tab_ = static_cast<Tab>(index);
                scroll_ = 0;
                expanded_.clear();
                if (tab_ == Tab::More && report_ != Report::Sending) feedback_seen_ = true;
                break;
            case Hit::Done: close_locked(); break;
            case Hit::CloseNote: slow_wifi_closed_ = slow_wifi_; break;
            case Hit::FullscreenOn: // at once, like the next one
                full_on = saved_.fullscreen_on = draft_.fullscreen_on = index == 1;
                if (!full_on) saved_.fullscreen = draft_.fullscreen = false;
                full = saved_.fullscreen;
                todo = Todo::Layout;
                break;
            case Hit::Layout: // at once, the other changes still wait for "save"
                if (full_available_ && saved_.fullscreen_on && saved_.fullscreen != (index == 1)) {
                    full_on = saved_.fullscreen_on;
                    full = saved_.fullscreen = draft_.fullscreen = index == 1;
                    todo = Todo::Layout;
                }
                break;
            case Hit::Connection:
                draft_.connection = index == 1 ? ConnectionMode::PreferWired : ConnectionMode::WiredOnly;
                break;
            case Hit::PairWireless:
                pair_on = index == 1;
                todo = Todo::Pair;
                break;
            case Hit::SwitchWifiOn:
                if (now < switching_until_) break;
                switching_until_ = now + kSwitchingMs;
                notice_.clear();
                todo = Todo::WifiOn;
                break;
            case Hit::ConnectWireless:
                if (calling_ && now < calling_until_) break;
                calling_ = true;
                calling_until_ = now + kCallingMs;
                notice_.clear();
                todo = Todo::Connect;
                break;
            case Hit::Size: draft_.size_level = index; break;
            case Hit::Dock: draft_.dock = static_cast<DockPosition>(index); break;
            case Hit::Fps: draft_.fps = index; break;
            case Hit::Codec: draft_.hevc = index == 1; break;
            case Hit::ReverseRestore: // switches: at once, nothing is interrupted
            case Hit::BgRender:
            case Hit::MediaPanel: {
                bool Settings::*const which = pressed == Hit::ReverseRestore ? &Settings::reverse_restore
                                              : pressed == Hit::BgRender ? &Settings::bg_render : &Settings::media_panel;
                apply_settings = saved_; // without what still waits for "save"
                apply_settings.*which = draft_.*which = index == 1;
                at_once = true;
                todo = Todo::Apply;
                break;
            }
            case Hit::ToggleStatus:
                status_open_ = !status_open_;
                if (status_open_) scroll_to_ = ScrollTo::Status; // the details open below the fold
                break;
            case Hit::FeedbackKind:
                if (report_ == Report::Sending) break;
                feedback_kind_ = index;
                report_ = Report::Choosing;
                break;
            case Hit::SendFeedback:
                if (feedback_kind_ < 0 || report_ == Report::Sending || report_ == Report::Taken || refused_locked()) break;
                report_ = Report::Sending;
                feedback = kFeedbackKinds[feedback_kind_].name;
                todo = Todo::Feedback;
                break;
            case Hit::Update:
                if (update_.offered() && !update_.busy()) todo = Todo::Update;
                break;
            case Hit::CheckUpdate:
                if (!update_.offered() && !update_.busy()) todo = Todo::CheckUpdate;
                break;
            case Hit::TogglePhone: {
                if (index < 0 || index >= static_cast<int>(phones_.size())) break;
                const std::string key = phone_key(phones_[index]);
                expanded_ = expanded_ == key ? std::string() : key;
                if (!expanded_.empty()) scroll_to_ = ScrollTo::Phone;
                break;
            }
            case Hit::ForgetWired:
            case Hit::ForgetWireless:
            case Hit::ForgetAll: {
                if (index < 0 || index >= static_cast<int>(phones_.size())) break;
                const PairedPhone& p = phones_[index];
                if (phone_key(p) != expanded_) break; // the list changed under the finger
                const Forgettable can = forgettable(p, wired_in_use_, wireless_in_use_);
                const bool wired = pressed != Hit::ForgetWireless, wireless = pressed != Hit::ForgetWired;
                if ((wired && !can.wired) || (wireless && !can.wireless)) break;
                if (confirm_ == pressed && now < confirm_until_) {
                    confirm_ = Hit::None;
                    if (wired) forget.wired_id = p.wired_id;
                    if (wireless) forget.wireless_id = p.wireless_id;
                    todo = Todo::Forget;
                } else {
                    confirm_ = pressed;
                    confirm_until_ = now + kConfirmMs;
                }
                break;
            }
            case Hit::Apply: {
                const bool need_reconnect = draft_.needs_reconnect(saved_);
                if (draft_ != saved_ && (!in_call_ || !interrupts_locked())) {
                    apply_settings = draft_;
                    todo = Todo::Apply;
                    // Before the reconnect starts: its first effects can reach the screen at once.
                    const bool stays = session_link_ != LinkKind::Wireless ||
                                       draft_.connection == ConnectionMode::PreferWired;
                    if (need_reconnect && phone_connected_locked() && stays) {
                        applying_ = true;
                        applying_link_ = session_link_;
                        applying_gap_seen_ = false;
                        applying_since_ = phase_since_ = now;
                    }
                }
                break;
            }
        }
        if ((pressed >= Hit::Connection && pressed <= Hit::Codec) || at_once ||
            pressed == Hit::Tab) {
            notice_.clear();
        }
    }

    if (todo == Todo::Forget && actions_.forget_phone) {
        actions_.forget_phone(forget.wired_id, forget.wireless_id);
    }
    if (todo == Todo::Pair && actions_.pair_wireless) actions_.pair_wireless(pair_on);
    if (todo == Todo::Connect && actions_.connect_wireless) actions_.connect_wireless();
    if (todo == Todo::Layout && actions_.set_fullscreen) actions_.set_fullscreen(full_on, full);
    if (todo == Todo::Feedback && actions_.send_feedback) actions_.send_feedback(feedback);
    if (todo == Todo::Update && actions_.install_update) actions_.install_update();
    if (todo == Todo::CheckUpdate && actions_.check_update) actions_.check_update();
    if (todo == Todo::WifiOn && actions_.switch_wifi_on) actions_.switch_wifi_on();
    if (todo == Todo::Apply && actions_.apply) {
        const ApplyResult r = actions_.apply(apply_settings);
        std::lock_guard<std::mutex> lk(mu_);
        const uint64_t now = now_ms();
        if (r != ApplyResult::Restarting) applying_ = false;
        if (r == ApplyResult::Failed) {
            notice_ = "保存失败，请再试一次";
            notice_until_ = now + kNoticeMs;
            if (at_once) {
                draft_.reverse_restore = saved_.reverse_restore;
                draft_.bg_render = saved_.bg_render;
                draft_.media_panel = saved_.media_panel;
            }
            return;
        }
        if (at_once) {
            saved_ = apply_settings;
            return;
        }
        const bool wireless_on = saved_.connection == ConnectionMode::WiredOnly &&
                                 apply_settings.connection == ConnectionMode::PreferWired;
        saved_ = apply_settings;
        if (wireless_on && r != ApplyResult::Restarting &&
            std::none_of(phones_.begin(), phones_.end(), [](const PairedPhone& p) { return !p.wireless_id.empty(); })) {
            guide_open_ = true; // the next thing to do, right at the top
            scroll_ = 0;
        }
        if (r == ApplyResult::Restarting) {
            close_locked();
        } else if (r == ApplyResult::Applied) {
            notice_ = "已保存并立即生效";
            notice_until_ = now + kNoticeMs;
        } else {
            notice_ = "已保存，下次连接手机时生效";
            notice_until_ = now + kNoticeMs;
        }
    }
}

// --- Frame ------------------------------------------------------------------------------------

AppUi::PanelView AppUi::panel_view_locked(int w, int h, uint64_t now) const {
    PanelView v;
    v.w = w;
    v.h = h;
    v.draft = draft_;
    v.phones = phones_;
    v.wired_in_use = wired_in_use_;
    v.wireless_in_use = wireless_in_use_;
    v.expanded = expanded_;
    if (now < confirm_until_) v.confirm = confirm_;
    v.guide_open = guide_open_;
    v.pressed = pressed_;
    v.pressed_index = pressed_index_;
    v.scroll = static_cast<int>(std::lround(scroll_));
    v.tab = tab_;
    v.status_open = status_open_;
    v.feedback_offered = static_cast<bool>(actions_.send_feedback);
    v.feedback_kind = feedback_kind_;
    v.report = report_;
    v.report_result = report_result_;
    v.update = update_;
    v.update_offered = static_cast<bool>(actions_.check_update);
    v.wireless = wireless_;
    v.session = session_link_;
    v.changed = draft_ != saved_;
    v.can_apply = v.changed && (!in_call_ || !interrupts_locked());
    v.hint = hint_locked(now);
    v.full_available = full_available_;
    v.status.push_back({"状态", session_active_ ? "已连接" : (phone_connected_locked() ? "正在连接" : "未连接")});
    if (session_active_) {
        v.status.push_back({"手机", display_name(session_phone_)});
        v.status.push_back({"连接方式", session_link_ == LinkKind::Wireless ? "无线" : "数据线"});
        v.status.push_back({"画面", std::to_string(kCanvasWidth) + " × " + std::to_string(kCanvasHeight)});
        v.status.push_back({"帧率", "最高 " + std::to_string(session_fps_) + " 帧"});
        v.status.push_back({"视频编码", session_codec_.empty() ? "—" : session_codec_});
    }
    return v;
}

AppUi::Frame AppUi::prepare(int win_w, int win_h, bool has_video, uint64_t now) {
    Frame out;
    const uint64_t dt = last_prepare_ && now > last_prepare_ ? std::min<uint64_t>(now - last_prepare_, 50) : 0;
    last_prepare_ = now;
    if (win_w != seen_w_ || win_h != seen_h_) {
        seen_w_ = win_w;
        seen_h_ = win_h;
        size_since_ = now;
    }
    const bool settled = now - size_since_ >= kResizeSettleMs;

    const float margin = std::clamp(win_h * 0.02f, 10.0f, 24.0f);
    const int panel_w = static_cast<int>(std::min(std::clamp(win_w * 0.42f, 480.0f, 560.0f),
                                                  win_w - 2 * margin));
    const int panel_h = static_cast<int>(win_h - 2 * margin);

    PageView page;
    PanelView panel;
    bool panel_open = false;
    std::string alert;
    bool note = false;
    RectF pressed_button;
    {
        std::lock_guard<std::mutex> lk(mu_);
        win_w_ = win_w;
        win_h_ = win_h;
        page_visible_ = !has_video;
        if (has_video) phase_since_ = now;
        if (applying_) {
            if (!has_video) applying_gap_seen_ = true;
            if ((has_video && applying_gap_seen_) || now >= applying_since_ + kConnectTimeoutMs) {
                applying_ = false;
            }
        }
        panel_open = panel_open_;
        page.w = win_w;
        page.h = win_h;
        page.page = current_page_locked(now);
        // Pages with a guide of their own have the user busy already.
        if (!problems_.empty() && page.page != Page::WirelessPairing && page.page != Page::FactoryPaired &&
            page.page != Page::WaitingTrust) page.problem = problems_.front();
        if (page.page == Page::WirelessPairing) page.pairing = wireless_;
        page.calling = page.page == Page::WaitingAny && calling_ && now < calling_until_;
        if (page.page == Page::WirelessUnavailable) {
            page.issue = wireless_.issue;
            page.phone = wireless_.phone;
        }
        page.switching = page.issue == WirelessIssue::WifiOff && now < switching_until_;
        if (page.page == Page::FactoryPaired) {
            page.on_cable = phase_ == LinkPhase::Blocked;
            page.phone = page.on_cable ? blocked_phone_ : wireless_.phone;
            page.car = car_name_.empty() ? "Tesla Model 3" : car_name_;
        }
        if (now < alert_until_) alert = alert_;
        note = shows_note_locked(now);
        if (note) alert = "车机连着 2.4G Wi-Fi，CarPlay 可能卡顿。建议换 5G Wi-Fi，或断开当前的 Wi-Fi";
        page.first_time = std::none_of(phones_.begin(), phones_.end(),
                                       [](const PairedPhone& p) { return !p.wired_id.empty(); });
        if (!panel_open_ && now < notice_until_) page.notice = notice_;
        if (!panel_open_ && pressed_ != Hit::None) {
            for (const auto& h : page_hits_) if (h.id == pressed_ && h.index == pressed_index_) pressed_button = h.rect;
        }
        if (panel_open || panel_pos_ > 0) panel = panel_view_locked(panel_w, panel_h, now);
    }

    if (!alert.empty()) {
        if (alert != drawn_alert_ || win_w != drawn_alert_w_ || win_h != drawn_alert_h_) {
            draw_alert(alert, note, win_w, win_h);
            drawn_alert_ = alert;
            drawn_alert_w_ = win_w;
            drawn_alert_h_ = win_h;
            out.alert_changed = true;
        }
        out.alert = &alert_canvas_;
        out.alert_rect = {std::round((win_w - alert_canvas_.width()) / 2.0f), std::round(margin * 1.5f),
                          static_cast<float>(alert_canvas_.width()), static_cast<float>(alert_canvas_.height())};
    } else if (!drawn_alert_.empty()) {
        drawn_alert_.clear();
        alert_canvas_ = Canvas();
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        note_rect_ = note ? out.alert_rect : RectF{};
    }

    if (!has_video) {
        if (!page_drawn_ || (settled && !(page == drawn_page_))) {
            page_canvas_.resize(page.w, page.h);
            dot_anchors_.clear();
            auto buttons = draw_page(page, dot_anchors_);
            drawn_page_ = page;
            page_drawn_ = true;
            out.page_changed = true;
            std::lock_guard<std::mutex> lk(mu_);
            page_hits_ = std::move(buttons);
        }
        out.page = &page_canvas_;
        out.page_kind = drawn_page_.page;
        animate_dots(drawn_page_.page, now, out.dots);
        if (pressed_button.w > 0) { // drawn by the GPU: no need to repaint the whole page
            const float r = pressed_button.h / 2;
            out.dots.push_back({pressed_button.cx(), pressed_button.cy(), r, kText.alpha(0.16f), 0,
                                pressed_button.w / 2 - r});
        }
        // During a resize the old picture stays centred until it is redrawn.
        for (auto& d : out.dots) {
            d.x += (win_w - drawn_page_.w) / 2.0f;
            d.y += (win_h - drawn_page_.h) / 2.0f;
        }
    } else if (page_drawn_) {
        page_drawn_ = false;
        page_canvas_.resize(0, 0);
        page_canvas_ = Canvas();
    }

    if (!panel_open && panel_pos_ <= 0) {
        if (panel_drawn_) {
            panel_drawn_ = false;
            panel_canvas_ = Canvas();
        }
        return out;
    }
    panel_pos_ = std::clamp(panel_pos_ + (panel_open ? dt / kOpenMs : -(dt / kCloseMs)), 0.0f, 1.0f);
    if (!panel_drawn_ || (settled && !(panel == drawn_panel_))) {
        if (panel.w != panel_canvas_.width() || panel.h != panel_canvas_.height()) {
            panel_canvas_.resize(panel.w, panel.h);
        }
        PanelLayout layout = draw_panel(panel);
        drawn_panel_ = panel;
        panel_drawn_ = true;
        out.panel_changed = true;
        std::lock_guard<std::mutex> lk(mu_);
        panel_hits_ = std::move(layout.hits);
        body_rect_ = layout.body;
        content_h_ = layout.content_h;
        const float max_scroll = std::max(0.0f, content_h_ - body_rect_.h);
        if ((scroll_to_ == ScrollTo::Phone && layout.phone_bottom > 0) ||
            (scroll_to_ == ScrollTo::Status && panel.status_open)) {
            const float bottom = scroll_to_ == ScrollTo::Phone ? layout.phone_bottom : layout.status_bottom;
            scroll_ = std::max(scroll_, scroll_ + bottom - body_rect_.bottom());
        }
        scroll_ = std::clamp(scroll_, 0.0f, max_scroll);
        scroll_to_ = ScrollTo::None;
    }
    const float e = ease_out(panel_pos_);
    out.dim = 0.45f * e;
    out.panel = &panel_canvas_;
    out.panel_rect = {std::round(win_w - (panel_canvas_.width() + margin) * e), std::round(margin),
                      static_cast<float>(panel_canvas_.width()), static_cast<float>(panel_canvas_.height())};
    std::lock_guard<std::mutex> lk(mu_);
    panel_rect_ = out.panel_rect;
    return out;
}

std::vector<AppUi::HitBox> AppUi::hit_boxes_for_test() const {
    std::lock_guard<std::mutex> lk(mu_);
    if (!panel_open_) return page_hits_;
    std::vector<HitBox> out = panel_hits_;
    for (auto& h : out) {
        h.rect.x += panel_rect_.x;
        h.rect.y += panel_rect_.y;
    }
    return out;
}

// --- Drawing ----------------------------------------------------------------------------------

AppUi::Steps AppUi::cable_steps(int active) {
    return {{"用数据线把手机插到车上的 USB 接口", "解锁手机，点弹窗里的“信任”，再输入锁屏密码", "CarPlay 画面会自动出现"},
            active, ""};
}

AppUi::Steps AppUi::pairing_steps(const WirelessStatus& s) {
    return {{"打开手机的“设置”，进入“蓝牙”", "点“" + car_name(s) + "”", "核对配对码，一样就点“配对”"},
            s.phase != WirelessPhase::Pairing || s.issue == WirelessIssue::BluetoothStarting ? -1 : s.passkey.empty() ? 1 : 2,
            !s.passkey.empty() ? "" :
            s.phone.empty() ? "列表里已经有这辆车的话，先忽略此设备，再重新点它"
                            : "车机自带蓝牙里还有：" + s.phone + "。要添加的是其中一台的话，先在车机蓝牙里忘记它，再在手机上忽略这辆车"};
}

AppUi::Steps AppUi::forget_steps(const std::string& phone, const std::string& car, bool on_cable) {
    return {{"车机：打开“蓝牙”设置，选“" + phone + "”，点“忘记”",
             "手机：“设置” > “蓝牙”，忽略“" + car + "”",
             on_cable ? "完成后会自动进入 CarPlay，不用拔线" : "完成后，在这里重新添加无线手机"},
            0, ""};
}

// A small card near the top: the phone's picture stays usable around it.
void AppUi::draw_alert(const std::string& text, bool button, int win_w, int win_h) {
    const float s = std::clamp(win_h / 1040.0f, 0.6f, 1.25f), size = 27 * s, line_h = size * 1.5f, pad = 26 * s;
    const float max_w = std::min(win_w * 0.86f, 900 * s) - 2 * pad;
    const auto lines = wrap(font_, text, size, max_w);
    float widest = 0;
    for (const auto& l : lines) widest = std::max(widest, font_.measure(l, size));
    const float button_h = button ? size * 2.1f : 0, gap = button ? 0.6f * pad : 0;
    const int w = static_cast<int>(widest + 2 * pad), h = static_cast<int>(line_h * lines.size() + 1.5f * pad + gap + button_h);
    alert_canvas_.resize(w, h);
    Canvas& c = alert_canvas_;
    c.reset_clip();
    c.clear();
    c.round_rect({0, 0, static_cast<float>(w), static_cast<float>(h)}, 24 * s, kPanel);
    c.round_rect_stroke({0, 0, static_cast<float>(w), static_cast<float>(h)}, 24 * s, 2.5f * s, kAmber);
    float y = 0.75f * pad;
    for (const auto& l : lines) {
        c.text(font_, l, w / 2.0f, y + size * 1.12f, size, kText, false, Canvas::Align::Center);
        y += line_h;
    }
    if (button) { // to say that it can be closed; a tap anywhere on the message does it
        const float bw = size * 6.5f;
        c.round_rect({(w - bw) / 2, y + gap, bw, button_h}, button_h / 2, kText.alpha(0.14f));
        c.text(font_, "知道了", w / 2.0f, y + gap + button_h / 2 + size * 0.36f, size, kText, true, Canvas::Align::Center);
    }
}

float AppUi::draw_steps(Canvas* c, const Steps& steps, float x, float y, float w, float size) {
    const float r = size * 0.78f, indent = 2 * r + size * 0.6f, line_h = size * 1.5f;
    const float top = y;
    for (int i = 0; i < static_cast<int>(steps.text.size()); ++i) {
        const auto lines = wrap(font_, steps.text[i], size, w - indent);
        if (c) {
            const bool done = steps.active > i, now = steps.active == i;
            const float cx = x + r, cy = y + line_h / 2;
            if (now) c->circle(cx, cy, r, kAccentTo);
            else c->circle(cx, cy, r, done ? kAccentTo.alpha(0.35f) : kText.alpha(0.10f));
            if (done) {
                c->line(cx - r * 0.42f, cy + r * 0.02f, cx - r * 0.08f, cy + r * 0.36f, r * 0.17f, kText);
                c->line(cx - r * 0.08f, cy + r * 0.36f, cx + r * 0.46f, cy - r * 0.34f, r * 0.17f, kText);
            } else {
                c->text(font_, std::to_string(i + 1), cx, cy + size * 0.29f, size * 0.82f, now ? kText : kTextDim, now,
                        Canvas::Align::Center);
            }
            float ly = y + line_h * 0.5f + size * 0.36f;
            for (const auto& l : lines) {
                c->text(font_, l, x + indent, ly, size, now || steps.active < 0 ? kText : kTextDim);
                ly += line_h;
            }
        }
        y += line_h * lines.size() + size * 0.5f;
    }
    if (!steps.note.empty()) {
        for (const auto& l : wrap(font_, steps.note, size * 0.86f, w - indent)) {
            if (c) c->text(font_, l, x + indent, y + size * 0.95f, size * 0.86f, kTextDim);
            y += line_h * 0.9f;
        }
    } else {
        y -= size * 0.5f;
    }
    return y - top;
}

std::vector<AppUi::HitBox> AppUi::draw_page(const PageView& v, std::vector<Dot>& anchors) {
    Canvas& c = page_canvas_;
    const float w = static_cast<float>(v.w), h = static_cast<float>(v.h);
    const bool wide = w >= 1.5f * h;
    const float s = std::clamp(std::min(w / (wide ? 1920.0f : 1180.0f), h / 1040.0f), 0.5f, 1.25f);
    const bool busy = v.page == Page::Connecting || v.page == Page::Applying || v.page == Page::WirelessConnecting;
    const bool cable = (v.page == Page::FactoryPaired && !v.on_cable) || v.page == Page::WaitingUsb || v.page == Page::WirelessNoPhone || v.page == Page::WirelessUnavailable;
    const bool air = v.page == Page::WaitingAny || v.page == Page::WaitingBluetooth || v.page == Page::WirelessPairing || v.page == Page::WirelessConnecting;
    const Color accent = v.page == Page::WaitingTrust || v.page == Page::FactoryPaired ? kAmber : v.page == Page::Failed || v.page == Page::Problem ? kRed : kAccent;

    // Picture and text: stacked in the card, side by side when maximized.
    const float k = s * (wide ? 1.4f : 1.05f);
    const float pic_w = 520 * k, pic_h = 240 * k;
    const float title_size = (wide ? 56 : 46) * s, detail_size = (wide ? 29 : 27) * s;
    const float line_h = detail_size * 1.55f;

    std::string title = "连接 iPhone", detail, action;
    std::optional<Steps> steps;
    int action_index = 1;
    Hit action_id = Hit::PairWireless;
    std::string action2; // next to it, less prominent
    Hit action2_id = Hit::None;
    switch (v.page) {
        case Page::WaitingUsb:
            if (v.first_time) steps = cable_steps(0);
            else detail = "用数据线把手机插到车上的 USB 接口";
            break;
        case Page::WaitingTrust:
            title = "请在手机上点“信任”";
            steps = cable_steps(1);
            break;
        case Page::Connecting:
            title = "正在连接";
            detail = "画面会自动出现，请不要拔线";
            break;
        case Page::Applying:
            title = "正在应用新设置";
            detail = "画面会自动恢复，请稍等";
            break;
        case Page::Failed:
            title = "连接失败";
            detail = "解锁手机看看有没有提示；没有的话，把数据线重新插一次";
            break;
        case Page::WaitingAny:
            title = v.calling ? "正在呼叫手机…" : "等待 iPhone";
            detail = "打开手机蓝牙，会自动无线连接；也可以插数据线";
            action = "立即连接";
            action_index = v.calling ? 0 : 1; // greyed out meanwhile
            action_id = Hit::ConnectWireless;
            break;
        case Page::WaitingBluetooth:
            title = "等待蓝牙服务";
            detail = "车机刚唤醒时需要几秒，准备好后会自动连接；也可以插数据线";
            break;
        case Page::WirelessNoPhone:
            detail = "插上数据线就能用；添加无线手机后，以后上车会自动连接";
            action = "添加无线手机";
            break;
        case Page::WirelessPairing:
            title = v.pairing.passkey.empty() ? "添加无线手机" : "配对码 " + v.pairing.passkey;
            if (v.pairing.issue == WirelessIssue::BluetoothStarting) {
                title = "等待蓝牙服务";
                detail = "车机的蓝牙准备好后，就可以添加手机";
            } else {
                steps = pairing_steps(v.pairing);
            }
            action = "取消";
            action_index = 0;
            break;
        case Page::WirelessConnecting:
            title = "正在无线连接";
            detail = "画面会自动出现；手机上如果有提示，请点允许";
            break;
        case Page::WirelessUnavailable:
            switch (v.issue) {
                case WirelessIssue::WifiOff:
                    title = v.switching ? "正在打开 Wi-Fi…" : "请打开车机的 Wi-Fi";
                    detail = "无线 CarPlay 需要打开 Wi-Fi，但不用连接任何网络。打开后会自动继续；也可以插数据线";
                    action = "打开 Wi-Fi";
                    action_index = v.switching ? 0 : 1;
                    action_id = Hit::SwitchWifiOn;
                    break;
                case WirelessIssue::PhoneForgot:
                    title = "需要重新配对";
                    detail = "“" + font_.fit(display_name(v.phone), detail_size, 360 * s) +
                             "”上已经没有这辆车的配对。先在 iPhone 的蓝牙里忽略这辆车（如果还在列表里），再点重新配对";
                    action = "重新配对";
                    action2 = "再试一次";
                    action2_id = Hit::ConnectWireless;
                    break;
                case WirelessIssue::NotAllowed:
                    title = "手机没有允许 CarPlay";
                    detail = "请在 iPhone 的“设置 → 通用 → CarPlay 车载”里允许这辆车；列表里没有的话，重新配对一次";
                    action = "再试一次";
                    action_id = Hit::ConnectWireless;
                    action2 = "重新配对";
                    action2_id = Hit::PairWireless;
                    break;
                case WirelessIssue::Hotspot:
                    detail = "车机没能创建无线热点。收起后再打开这里会重试；也可以插数据线";
                    break;
                case WirelessIssue::Bluetooth:
                    title = "蓝牙服务没有响应";
                    detail = "恢复后会自动连接；也可以插数据线";
                    break;
                default:
                    detail = "无线暂时不可用，会自动重试；请先用数据线连接";
                    break;
            }
            break;
        case Page::Problem:
            title = v.problem.title;
            break;
        case Page::FactoryPaired: {
            const std::string phone = font_.fit(display_name(v.phone), detail_size, 360 * s);
            title = "请先移除车机蓝牙配对";
            steps = forget_steps(phone, font_.fit(v.car, detail_size, 360 * s), v.on_cable);
            detail = "“" + phone + "”还和车机自带的蓝牙配对着，可能让 CarPlay 通话没有声音，或无线连不上";
            break;
        }
    }
    if (!v.notice.empty()) detail = v.notice;

    const float text_w = wide ? w * 0.36f : std::min(w * 0.82f, 820 * s);
    const auto wrapped = [&](const std::vector<std::string>& texts) {
        std::vector<std::string> out;
        for (const auto& t : texts) for (auto& l : wrap(font_, t, detail_size, text_w)) out.push_back(std::move(l));
        return out;
    };
    // A problem that blocks is all the page is about; another one stands below what the page says.
    const auto lines = v.page == Page::Problem && v.notice.empty() ? wrapped(v.problem.lines)
                     : detail.empty() ? std::vector<std::string>() : wrapped({detail});
    const auto warning = v.page == Page::Problem ? std::vector<std::string>() : wrapped(v.problem.lines);
    const float warning_h = warning.empty() ? 0 : line_h * warning.size() + 18 * s;
    float steps_w = 0; // as wide as its longest line, so that the block can be centred
    if (steps) {
        for (const auto& t : steps->text) steps_w = std::max(steps_w, font_.measure(t, detail_size));
        steps_w = std::min(text_w, std::max(steps_w, font_.measure(steps->note, detail_size * 0.86f)) + detail_size * 2.3f);
    }
    const float steps_h = steps ? draw_steps(nullptr, *steps, 0, 0, steps_w, detail_size) + 14 * s : 0;
    const float bh = std::max(68 * s, 52.0f), fs = std::max(27 * s, 21.0f);
    const float action_h = action.empty() ? 0 : bh + 34 * s;
    const float text_h = title_size * 1.25f + 14 * s + steps_h + line_h * lines.size() + warning_h + action_h;

    float ox, oy, tx, ty;
    if (wide) {
        const float gap = 130 * s;
        float widest = std::max(steps_w, font_.measure(title, title_size, true));
        for (const auto& l : lines) widest = std::max(widest, font_.measure(l, detail_size));
        for (const auto& l : warning) widest = std::max(widest, font_.measure(l, detail_size));
        ox = (w - pic_w - gap - widest) / 2;
        oy = (h - pic_h) / 2;
        tx = ox + pic_w + gap;
        ty = (h - text_h) / 2;
    } else {
        const float gap = (steps ? 52 : 72) * s;
        ox = (w - pic_w) / 2;
        oy = (h - pic_h - gap - text_h) / 2;
        tx = w / 2;
        ty = oy + pic_h + gap;
    }

    c.backdrop(kBackTop, kBackBottom, ox + pic_w / 2, oy + pic_h / 2,
               std::max(pic_w, pic_h) * 0.95f, Color{accent.r, accent.g, accent.b, 0.20f});

    // Phone -- cable -- car screen, in a 520x240 design box.
    const auto X = [&](float x) { return ox + x * k; };
    const auto Y = [&](float y) { return oy + y * k; };
    const auto R = [&](float x, float y, float rw, float rh) { return RectF{X(x), Y(y), rw * k, rh * k}; };
    const Color frame = kFrame, idle = rgb(0x6A7080), glass = kGlass;

    c.round_rect(R(0, 0, 118, 240), 26 * k, glass);
    c.round_rect_stroke(R(0, 0, 118, 240), 26 * k, 4 * k, frame);
    c.round_rect(R(41, 14, 36, 9), 5 * k, frame.alpha(0.55f));
    c.round_rect(R(272, 38, 248, 164), 20 * k, glass);
    c.round_rect_stroke(R(272, 38, 248, 164), 20 * k, 4 * k, frame);
    for (int i = 0; i < 8; ++i) {
        const float ax = 272 + 31 + (i % 4) * 50.0f, ay = 38 + 32 + (i / 4) * 58.0f;
        const Color tile = busy ? kAccent.alpha(i % 3 == 0 ? 0.95f : i % 3 == 1 ? 0.65f : 0.40f)
                                : kText.alpha(0.13f);
        c.round_rect(R(ax, ay, 36, 36), 10 * k, tile);
    }

    if (air) { // no cable: waves from the phone to the car
        if (!busy) {
            for (int i = 0; i < 3; ++i) {
                // Opaque, fading towards the background: overlapping line ends would show otherwise.
                const float fade = 0.92f - i * 0.25f;
                const Color wave{kAccent.r * fade + 0.13f * (1 - fade), kAccent.g * fade + 0.12f * (1 - fade),
                                 kAccent.b * fade + 0.20f * (1 - fade), 1};
                const float rad = 22.0f + i * 20, a0 = -0.75f, step = 1.5f / 12;
                for (int j = 0; j < 12; ++j) {
                    const float a = a0 + j * step, b = a + step;
                    c.line(X(140 + rad * std::cos(a)), Y(120 + rad * std::sin(a)), X(140 + rad * std::cos(b)),
                           Y(120 + rad * std::sin(b)), 6 * k, wave);
                }
            }
            anchors.push_back({X(140), Y(120), 26 * k, kAccent});
        }
    } else if (cable) {
        c.line(X(196), Y(120), X(270), Y(120), 6 * k, idle);
        c.round_rect(R(166, 107, 32, 26), 6 * k, frame);
        c.round_rect(R(152, 113, 14, 14), 3 * k, frame.alpha(0.6f));
        anchors.push_back({X(135), Y(120), 32 * k, kAccent});
    } else {
        c.line(X(150), Y(120), X(270), Y(120), 6 * k, busy ? kAccent.alpha(0.40f) : idle);
        c.round_rect(R(119, 107, 32, 26), 6 * k, frame);
    }

    if (v.page == Page::WaitingTrust) {
        c.round_rect(R(14, 76, 90, 92), 14 * k, rgb(0x2C303D));
        c.round_rect(R(30, 92, 58, 7), 3.5f * k, kText.alpha(0.75f));
        c.round_rect(R(38, 106, 42, 7), 3.5f * k, kText.alpha(0.35f));
        c.round_rect(R(26, 128, 66, 26), 13 * k, kAmber);
        anchors.push_back({X(59), Y(141), 56 * k, kAmber});
    } else {
        for (int i = 0; i < 9; ++i) {
            c.round_rect(R(22 + (i % 3) * 27.0f, 62 + (i / 3) * 30.0f, 20, 20), 6 * k,
                         busy ? kAccent.alpha(i % 2 ? 0.45f : 0.85f) : kText.alpha(0.13f));
        }
        c.round_rect(R(41, 220, 36, 5), 2.5f * k, frame.alpha(0.35f));
    }
    if (busy) {
        anchors.push_back({X(152), Y(120), 7 * k, rgb(0xE3DAFF)});
        anchors.push_back({X(268), Y(120), 7 * k, rgb(0xE3DAFF)});
    }
    if (v.page == Page::Failed || v.page == Page::Problem) {
        c.circle(X(211), Y(120), 25 * k, rgb(0x14161F));
        c.circle(X(211), Y(120), 20 * k, kRed);
        c.line(X(211), Y(110), X(211), Y(122), 4.5f * k, kText);
        c.circle(X(211), Y(130), 2.6f * k, kText);
    }

    const auto align = wide ? Canvas::Align::Left : Canvas::Align::Center;
    c.text(font_, title, tx, ty + title_size, title_size, kText, true, align);
    float y = ty + title_size * 1.25f + 14 * s;
    if (steps) {
        draw_steps(&c, *steps, wide ? tx : tx - steps_w / 2, y + 7 * s, steps_w, detail_size);
        y += steps_h;
    }
    for (const auto& l : lines) {
        c.text(font_, l, tx, y + detail_size * 1.1f, detail_size, kTextDim, false, align);
        y += line_h;
    }
    if (!warning.empty()) y += 18 * s;
    for (const auto& l : warning) {
        c.text(font_, l, tx, y + detail_size * 1.1f, detail_size, kAmber, false, align);
        y += line_h;
    }

    std::vector<HitBox> buttons;
    if (!action.empty()) {
        const float bw = font_.measure(action, fs) + bh * 1.1f;
        const float bw2 = action2.empty() ? 0 : font_.measure(action2, fs) + bh * 1.1f, between = action2.empty() ? 0 : 20 * s;
        const RectF b{wide ? tx : tx - (bw + between + bw2) / 2, y + 34 * s, bw, bh};
        if (action_index == 1) c.round_rect(b, bh / 2, kAccentFrom, kAccentTo);
        else c.round_rect(b, bh / 2, kButton);
        c.text(font_, action, b.cx(), b.cy() + fs * 0.36f, fs, kText, false, Canvas::Align::Center);
        buttons.push_back({b, action_id, action_id == Hit::PairWireless ? action_index : 0, false});
        if (!action2.empty()) {
            const RectF b2{b.right() + between, b.y, bw2, bh};
            c.round_rect(b2, bh / 2, kButton);
            c.text(font_, action2, b2.cx(), b2.cy() + fs * 0.36f, fs, kText, false, Canvas::Align::Center);
            buttons.push_back({b2, action2_id, action2_id == Hit::PairWireless ? 1 : 0, false});
        }
    }
    const float icon = fs, pad = bh * 0.42f, gap = fs * 0.5f;
    const float bw = pad * 2 + icon + gap + font_.measure("设置", fs);
    const RectF btn{w - bw - 32 * s, 32 * s, bw, bh};
    const Color fill = kButton;
    c.round_rect(btn, bh / 2, fill);
    c.round_rect_stroke(btn, bh / 2, 1.5f, kText.alpha(0.10f));
    draw_sliders_icon(c, btn.x + pad + icon / 2, btn.cy(), icon, kText, fill);
    c.text(font_, "设置", btn.x + pad + icon + gap, btn.cy() + fs * 0.36f, fs, kText);
    buttons.insert(buttons.begin(), {btn, Hit::OpenSettings, 0, false});
    return buttons;
}

void AppUi::animate_dots(Page page, uint64_t now, std::vector<Dot>& out) const {
    if (dot_anchors_.empty()) return;
    const float t = static_cast<float>(now % 1800) / 1800.0f;
    if ((page == Page::Connecting || page == Page::Applying || page == Page::WirelessConnecting) && dot_anchors_.size() >= 2) {
        const Dot &a = dot_anchors_[0], &b = dot_anchors_[1];
        for (int i = 0; i < 3; ++i) {
            const float p = std::fmod(t + i / 3.0f, 1.0f);
            Dot d = a;
            d.x = a.x + (b.x - a.x) * p;
            d.color.a = std::sin(p * 3.14159f);
            out.push_back(d);
        }
        return;
    }
    // A ripple around the spot that needs the user's hand.
    Dot d = dot_anchors_[0];
    d.ring = d.radius * 0.14f;
    d.radius *= 0.25f + 0.75f * ease_out(t);
    d.color.a = 0.9f * (1.0f - t);
    out.push_back(d);
}

AppUi::PanelLayout AppUi::draw_panel(const PanelView& v) {
    PanelLayout out;
    std::vector<HitBox>& hits = out.hits;
    RectF& body = out.body;
    Canvas& c = panel_canvas_;
    const float w = static_cast<float>(v.w), h = static_cast<float>(v.h);
    const float u = std::clamp(h / 1000.0f, 0.85f, 1.0f);
    const float pad = 30 * u, inner = w - 2 * pad;
    const auto pressed = [&](Hit id, int index) { return v.pressed == id && v.pressed_index == index; };

    c.reset_clip();
    c.clear();
    c.round_rect({0, 0, w, h}, 34 * u, kPanel);
    c.round_rect_stroke({0, 0, w, h}, 34 * u, 1.5f, kText.alpha(0.09f));

    // Header
    const float title_h = 100 * u, tabs_h = 60 * u, head_h = title_h + tabs_h + 22 * u;
    c.text(font_, "投屏设置", pad, title_h / 2 + 13 * u, 35 * u, kText, true);
    const RectF done{w - pad - 104 * u, (title_h - 60 * u) / 2, 104 * u, 60 * u};
    c.round_rect(done, done.h / 2, pressed(Hit::Done, 0) ? kTilePressed : kTile);
    c.text(font_, "关闭", done.cx(), done.cy() + 9 * u, 25 * u, kText, false, Canvas::Align::Center);
    hits.push_back({done.inset(-10 * u), Hit::Done, 0, false});

    // Several short words side by side, one of them chosen.
    const auto segments = [&](const RectF& r, const Color& back, float size, Hit id, bool scrolls, int chosen_value,
                              std::initializer_list<std::pair<int, const char*>> items) {
        c.round_rect(r, r.h / 2, back);
        const float gap = 5 * u, sw = (r.w - 2 * gap) / items.size();
        float x = r.x + gap;
        for (const auto& [value, name] : items) {
            const RectF b{x, r.y + gap, sw, r.h - 2 * gap};
            const bool on = value == chosen_value;
            if (on) c.round_rect(b, b.h / 2, kAccentFrom, kAccentTo);
            else if (pressed(id, value)) c.round_rect(b, b.h / 2, kTilePressed);
            c.text(font_, name, b.cx(), b.cy() + size * 0.36f, size, on ? kText : kTextDim, false, Canvas::Align::Center);
            hits.push_back({{b.x, r.y, b.w, r.h}, id, value, scrolls});
            x += sw;
        }
    };
    segments({pad, title_h, inner, tabs_h}, kTileInset, 25 * u, Hit::Tab, false, static_cast<int>(v.tab),
             {{static_cast<int>(Tab::Connection), "连接"}, {static_cast<int>(Tab::Picture), "画面"},
              {static_cast<int>(Tab::More), "更多"}});

    // Footer: only while there is something to save or to say.
    const float foot_h = v.changed ? 142 * u : !v.hint.empty() ? 62 * u : 0;
    if (foot_h > 0) {
        c.line(0, h - foot_h, w, h - foot_h, 1.5f, kLine);
        c.text(font_, v.hint, w / 2, h - foot_h + 36 * u, 20 * u, kTextDim, false, Canvas::Align::Center);
    }
    if (v.changed) {
        const RectF apply{pad, h - 88 * u, inner, 66 * u};
        if (!v.can_apply) c.round_rect(apply, apply.h / 2, kTile);
        else if (pressed(Hit::Apply, 0)) c.round_rect(apply, apply.h / 2, kAccentTo);
        else c.round_rect(apply, apply.h / 2, kAccentFrom, kAccentTo);
        c.text(font_, "保存并应用", apply.cx(), apply.cy() + 9 * u, 26 * u, v.can_apply ? kText : kTextOff, v.can_apply,
               Canvas::Align::Center);
        hits.push_back({apply, Hit::Apply, 0, false});
    }

    // Body
    body = {0, head_h, w, h - head_h - std::max(foot_h, 16 * u) - 1};
    c.set_clip(body);
    const float top = body.y - v.scroll;
    float y = top + 2 * u;

    const auto section = [&](const char* title) {
        c.text(font_, title, pad, y + 25 * u, 21 * u, kTextDim);
        y += 40 * u;
    };
    const auto tile = [&](const RectF& r, bool selected, Hit id, int index) {
        c.round_rect(r, 18 * u, pressed(id, index) ? kTilePressed : kTile);
        if (selected) {
            c.round_rect(r, 18 * u, kAccentTo.alpha(0.42f));
            c.round_rect_stroke(r, 18 * u, 2.5f * u, kAccent);
        }
        hits.push_back({r, id, index, true});
    };

    const auto arrow = [&](float right, float cy, bool open) {
        const float ax = right - 34 * u, d = (open ? -5 : 5) * u;
        c.line(ax - 9 * u, cy - d, ax, cy + d, 3 * u, kTextDim);
        c.line(ax, cy + d, ax + 9 * u, cy - d, 3 * u, kTextDim);
    };
    // A row of a card, to be switched on and off as a whole.
    const auto switch_row = [&](const RectF& r, const char* title, const char* note, bool on, Hit id) {
        if (pressed(id, on ? 0 : 1)) c.round_rect(r, 18 * u, kTilePressed);
        c.text(font_, title, r.x + 22 * u, r.y + 39 * u, 25 * u, kText);
        c.text(font_, note, r.x + 22 * u, r.y + 68 * u, 18 * u, kTextDim);
        toggle(c, {r.right() - 98 * u, r.cy() - 22 * u, 76 * u, 44 * u}, on);
        hits.push_back({r, id, on ? 0 : 1, true});
    };

    if (v.tab == Tab::Connection) {
        section("连接方式");
        {
            static const struct { ConnectionMode mode; const char *name, *note; } kModes[] = {
                {ConnectionMode::WiredOnly, "仅有线", "插数据线才连接"},
                {ConnectionMode::PreferWired, "优先有线", "没插线时自动无线"},
            };
            const float gap = 12 * u, tw = (inner - gap) / 2;
            for (int i = 0; i < 2; ++i) {
                const bool on = v.draft.connection == kModes[i].mode;
                const RectF r{pad + i * (tw + gap), y, tw, 88 * u};
                tile(r, on, Hit::Connection, i);
                c.text(font_, kModes[i].name, r.cx(), r.y + 39 * u, 26 * u, kText, false, Canvas::Align::Center);
                c.text(font_, kModes[i].note, r.cx(), r.y + 69 * u, 18 * u, on ? kText.alpha(0.75f) : kTextDim, false,
                       Canvas::Align::Center);
            }
            y += (88 + 12) * u;
        }
        // While wireless is on, phones are added here: right below the choice, with the guide.
        const bool pairing = v.wireless.phase == WirelessPhase::Pairing;
        if (v.wireless.phase != WirelessPhase::Off && v.session != LinkKind::Wireless) {
            const Steps steps = pairing_steps(v.wireless);
            const bool guide = pairing || v.guide_open;
            const float steps_w = inner - 44 * u;
            const RectF r{pad, y, inner, 72 * u + (guide ? draw_steps(nullptr, steps, 0, 0, steps_w, 21 * u) + 22 * u : 0)};
            const float bw = 92 * u;
            const RectF b{r.right() - bw - 16 * u, r.y + 9 * u, bw, 54 * u};
            c.round_rect(r, 18 * u, kTile);
            if (guide) c.round_rect_stroke(r, 18 * u, 2.5f * u, kAccent);
            const bool down = pressed(Hit::PairWireless, pairing ? 0 : 1);
            if (!pairing && v.guide_open) c.round_rect(b, b.h / 2, down ? kAccentTo : kAccentFrom, kAccentTo);
            else c.round_rect(b, b.h / 2, down ? kRaisedPressed : kRaised);
            c.text(font_, pairing ? "取消" : v.guide_open ? "开始" : "添加", b.cx(), b.cy() + 8 * u, 22 * u, kText, false,
                   Canvas::Align::Center);
            hits.push_back({{b.x - 12 * u, r.y, b.w + 28 * u, 72 * u}, Hit::PairWireless, pairing ? 0 : 1, true});
            // The phone on the cable is the one most likely meant.
            const bool this_phone = v.session == LinkKind::Wired &&
                                    std::any_of(v.phones.begin(), v.phones.end(), [&](const PairedPhone& p) {
                                        return p.wired_id == v.wired_in_use && p.wireless_id.empty();
                                    });
            c.text(font_, pairing ? (v.wireless.issue == WirelessIssue::BluetoothStarting ? "等待蓝牙服务…" : v.wireless.passkey.empty() ? "正在等待手机…" : "配对码 " + v.wireless.passkey)
                                  : this_phone ? "让这台手机也能无线连接" : "添加无线手机",
                   r.x + 22 * u, r.y + 44 * u, 24 * u, kText);
            if (guide) draw_steps(&c, steps, r.x + 22 * u, r.y + 74 * u, steps_w, 21 * u);
            y = r.bottom();
        } else if (v.draft.connection == ConnectionMode::PreferWired && v.session != LinkKind::Wireless) {
            c.text(font_, "保存后，可以在这里添加无线手机", pad, y + 20 * u, 20 * u, kTextDim);
            y += 26 * u;
        }
        y += 24 * u;

        section("已配对手机");
        if (v.phones.empty()) {
            const RectF r{pad, y, inner, 72 * u};
            c.round_rect(r, 18 * u, kTile);
            c.text(font_, "还没有配对过手机", r.x + 22 * u, r.cy() + 8 * u, 23 * u, kTextDim);
            y += 72 * u;
        }
        for (size_t i = 0; i < v.phones.size(); ++i) {
            const PairedPhone& p = v.phones[i];
            const int index = static_cast<int>(i);
            const bool wired = !p.wired_id.empty(), wireless = !p.wireless_id.empty();
            const bool open = phone_key(p) == v.expanded;
            const bool wired_used = wired && p.wired_id == v.wired_in_use;
            const bool wireless_used = wireless && p.wireless_id == v.wireless_in_use;
            const bool running = (v.session == LinkKind::Wired && wired_used) ||
                                 (v.session == LinkKind::Wireless && wireless_used);

            // What can be forgotten, and what to say about it.
            struct Button { Hit id; const char* label; };
            std::vector<Button> buttons;
            const Forgettable can = forgettable(p, v.wired_in_use, v.wireless_in_use);
            if (can.wired) buttons.push_back({Hit::ForgetWired, wireless ? "仅忘记有线" : "忘记"});
            if (can.wireless) buttons.push_back({Hit::ForgetWireless, wired ? "仅忘记无线" : "忘记"});
            if (can.wired && can.wireless) buttons.push_back({Hit::ForgetAll, "全部忘记"});
            // Always one line below the buttons: they must not move away under a finger that taps twice.
            std::string note = "忘记后，要重新配对才能再连接";
            if (open && v.confirm == Hit::ForgetWired) note = "再点一次确认。以后插线要重新点“信任”";
            else if (open && v.confirm == Hit::ForgetWireless) note = "再点一次确认。以后要重新添加无线";
            else if (open && v.confirm == Hit::ForgetAll) note = "再点一次确认。有线和无线都要重新配对";
            else if (wired_used) note = wireless && can.wireless ? "正插着数据线，拔线后才能忘记有线" : "正插着数据线，拔线后才能忘记";
            else if (wireless_used) note = wired ? "正在无线连接，断开后才能忘记无线" : "正在无线连接，断开后才能忘记";

            const float head_h = 84 * u, line = 28 * u, button_h = 60 * u;
            const auto lines = open ? wrap(font_, note, 19 * u, inner - 44 * u) : std::vector<std::string>();
            const float note_h = line * lines.size(), between = !lines.empty() && !buttons.empty() ? 8 * u : 0;
            const float open_h = note_h + between + (buttons.empty() ? 0 : button_h) + 18 * u;
            const RectF r{pad, y, inner, head_h + (open ? open_h : 0)}, head{pad, y, inner, head_h};
            c.round_rect(r, 18 * u, kTile);
            if (pressed(Hit::TogglePhone, index)) c.round_rect(head, 18 * u, kTilePressed);
            hits.push_back({head, Hit::TogglePhone, index, true});
            arrow(r.right(), head.cy(), open);
            float right = r.right() - 62 * u;
            if (running) {
                c.text(font_, "正在使用", right, head.cy() + 7 * u, 20 * u, kAccent, false, Canvas::Align::Right);
                right -= font_.measure("正在使用", 20 * u) + 14 * u;
            }
            c.text(font_, font_.fit(display_name(p.name), 25 * u, right - r.x - 22 * u), r.x + 22 * u, r.y + 38 * u, 25 * u, kText);
            std::string links = wired && wireless ? "数据线 · 无线" : wired ? "数据线" : "无线";
            if (p.name.empty()) links += " · 连接一次后显示名称";
            c.text(font_, links, r.x + 22 * u, r.y + 67 * u, 18 * u, kTextDim);
            if (open) {
                float ly = r.y + head_h;
                const float gap = 10 * u, n = static_cast<float>(buttons.size());
                const float bw = (inner - 44 * u - gap * (n - 1)) / std::max(n, 1.0f);
                for (size_t k = 0; k < buttons.size(); ++k) {
                    const RectF b{r.x + 22 * u + k * (bw + gap), ly, bw, button_h};
                    const bool confirm = v.confirm == buttons[k].id;
                    c.round_rect(b, 16 * u, confirm ? kRed : pressed(buttons[k].id, index) ? kRaisedPressed : kRaised);
                    c.text(font_, confirm ? "确认忘记" : buttons[k].label, b.cx(), b.cy() + 8 * u, 21 * u, kText, false,
                           Canvas::Align::Center);
                    hits.push_back({b, buttons[k].id, index, true});
                }
                ly += (buttons.empty() ? 0 : button_h) + between;
                for (const auto& l : lines) {
                    c.text(font_, l, r.x + 22 * u, ly + 19 * u, 19 * u, v.confirm != Hit::None ? kText : kTextDim);
                    ly += line;
                }
                out.phone_bottom = r.bottom() + 10 * u;
            }
            y = r.bottom() + 10 * u;
        }
        y += 14 * u;

        if (v.status.size() == 1) { // not connected: nothing to open
            const RectF r{pad, y, inner, 72 * u};
            c.round_rect(r, 18 * u, kTile);
            c.text(font_, "连接状态", r.x + 22 * u, r.cy() + 8 * u, 24 * u, kText);
            c.text(font_, v.status[0].second, r.right() - 22 * u, r.cy() + 7 * u, 21 * u, kTextDim, false, Canvas::Align::Right);
            y = r.bottom() + 14 * u;
        } else {
            const float row = 44 * u;
            const RectF r{pad, y, inner, 72 * u + (v.status_open ? row * v.status.size() + 12 * u : 0)};
            const RectF head{pad, y, inner, 72 * u};
            c.round_rect(r, 18 * u, kTile);
            if (pressed(Hit::ToggleStatus, 0)) c.round_rect(head, 18 * u, kTilePressed);
            c.text(font_, "连接状态", r.x + 22 * u, head.cy() + 8 * u, 24 * u, kText);
            if (!v.status_open) {
                c.text(font_, v.status[0].second, r.right() - 62 * u, head.cy() + 7 * u, 21 * u, kTextDim, false,
                       Canvas::Align::Right);
            }
            arrow(r.right(), head.cy(), v.status_open);
            hits.push_back({head, Hit::ToggleStatus, 0, true});
            if (v.status_open) {
                float ry = r.y + 72 * u;
                for (const auto& kv : v.status) {
                    c.text(font_, kv.first, r.x + 22 * u, ry + 28 * u, 21 * u, kTextDim);
                    c.text(font_, font_.fit(kv.second, 21 * u, inner * 0.62f), r.right() - 22 * u, ry + 28 * u,
                           21 * u, kText, false, Canvas::Align::Right);
                    ry += row;
                }
            }
            y = out.status_bottom = r.bottom() + 14 * u;
        }
    } else if (v.tab == Tab::Picture) {
        // Takes effect with the tap, unlike the rest of this page.
        {
            const bool on = v.draft.fullscreen_on;
            const RectF r{pad, y, inner, (on ? 176 : 88) * u};
            c.round_rect(r, 18 * u, kTile);
            switch_row({r.x, r.y, r.w, 88 * u}, "使用全屏",
                       !v.full_available ? "重启中控屏后可用" : "三指左滑进入，右滑返回卡片", on, Hit::FullscreenOn);
            if (on) {
                const int next = v.draft.fullscreen ? 0 : 1;
                const RectF b{r.x + 16 * u, r.y + 94 * u, r.w - 32 * u, 66 * u};
                c.round_rect(b, b.h / 2, pressed(Hit::Layout, next) ? kRaisedPressed : kRaised);
                c.text(font_, next ? "进入全屏" : "返回卡片", b.cx(), b.cy() + 9 * u, 25 * u,
                       v.full_available ? kText : kTextOff, false, Canvas::Align::Center);
                hits.push_back({b, Hit::Layout, next, true});
            }
            y = r.bottom() + 24 * u;
        }

        section("显示大小");
        {
            static const char* kNames[kDisplaySizeLevels] = {"最大", "较大", "适中", "较小", "最小"};
            const float gap = 10 * u, tw = (inner - gap * (kDisplaySizeLevels - 1)) / kDisplaySizeLevels;
            for (int i = 0; i < kDisplaySizeLevels; ++i) {
                const bool on = v.draft.size_level == i + 1;
                const RectF r{pad + i * (tw + gap), y, tw, 104 * u};
                tile(r, on, Hit::Size, i + 1);
                const float g = (44 - i * 7) * u;
                c.round_rect({r.cx() - g / 2, r.y + 39 * u - g / 2, g, g}, g * 0.26f, on ? kText : kText.alpha(0.42f));
                c.text(font_, kNames[i], r.cx(), r.bottom() - 17 * u, 20 * u, on ? kText : kTextDim, false,
                       Canvas::Align::Center);
            }
            y += (104 + 24) * u;
        }

        section("图标栏位置");
        {
            static const struct { DockPosition dock; const char* name; } kDocks[] = {
                {DockPosition::Auto, "自动"}, {DockPosition::Bottom, "底部"}, {DockPosition::Driver, "左侧"}};
            const float gap = 10 * u, tw = (inner - gap * 2) / 3;
            for (int i = 0; i < 3; ++i) {
                const DockPosition dock = kDocks[i].dock;
                const bool on = v.draft.dock == dock;
                const RectF r{pad + i * (tw + gap), y, tw, 104 * u};
                tile(r, on, Hit::Dock, static_cast<int>(dock));
                // A small picture with the dock where it would be; both places, faintly, if the phone chooses.
                const RectF screen{r.cx() - 29 * u, r.y + 16 * u, 58 * u, 44 * u};
                const Color bar = kText.alpha((on ? 1.0f : 0.5f) * (dock == DockPosition::Auto ? 0.5f : 1.0f));
                c.round_rect_stroke(screen, 9 * u, 2.5f * u, kText.alpha(on ? 0.85f : 0.42f));
                if (dock != DockPosition::Driver) {
                    c.round_rect({screen.x + 7 * u, screen.bottom() - 15 * u, screen.w - 14 * u, 8 * u}, 3 * u, bar);
                }
                if (dock != DockPosition::Bottom) {
                    const float cut = dock == DockPosition::Auto ? 26 * u : 14 * u;
                    c.round_rect({screen.x + 7 * u, screen.y + 7 * u, 8 * u, screen.h - cut}, 3 * u, bar);
                }
                c.text(font_, kDocks[i].name, r.cx(), r.bottom() - 16 * u, 20 * u, on ? kText : kTextDim, false,
                       Canvas::Align::Center);
            }
            y += (104 + 24) * u;
        }

        {
            const float row = 78 * u, seg_w = 236 * u;
            const RectF r{pad, y, inner, 2 * row};
            c.round_rect(r, 18 * u, kTile);
            c.line(r.x + 22 * u, r.y + row, r.right() - 22 * u, r.y + row, 1.5f, kLine);
            const auto choice = [&](float ry, const char* title, Hit id, int value,
                                    std::initializer_list<std::pair<int, const char*>> items) {
                c.text(font_, title, r.x + 22 * u, ry + row / 2 + 9 * u, 25 * u, kText);
                segments({r.right() - 14 * u - seg_w, ry + 11 * u, seg_w, row - 22 * u}, kTileInset, 22 * u, id, true, value,
                         items);
            };
            choice(r.y, "画面帧率", Hit::Fps, v.draft.fps, {{60, "60 帧"}, {30, "30 帧"}});
            choice(r.y + row, "视频编码", Hit::Codec, v.draft.hevc ? 1 : 0, {{0, "H.264"}, {1, "H.265"}});
            y = r.bottom() + 10 * u;
            c.text(font_, "推荐 60 帧和 H.264，H.265 还在试验", pad + 4 * u, y + 20 * u, 18 * u, kTextDim);
            y += 34 * u;
        }
    } else {
        if (v.update_offered && !v.update.offered()) { // the version, and whether it is the newest
            using Phase = UpdateState::Phase;
            std::string say = "每天自动检查一次新版本", label = "检查更新";
            Color color = kTextDim;
            switch (v.update.phase) {
                case Phase::Checking: say = "正在连接更新服务器"; label = "正在检查…"; break;
                case Phase::UpToDate: say = "已经是最新版本"; color = kGreen; break;
                case Phase::CheckFailed: say = "连接失败，请检查网络"; label = "重新检查"; color = kAmber; break;
                default: break;
            }
            const RectF r{pad, y, inner, 100 * u};
            c.round_rect(r, 18 * u, kTile);
            const RectF b{r.right() - 172 * u, r.cy() - 30 * u, 150 * u, 60 * u};
            const float width = b.x - r.x - 40 * u;
            c.text(font_, font_.fit("当前版本 " CARPLAY_VERSION, 25 * u, width), r.x + 22 * u, r.y + 43 * u, 25 * u, kText);
            c.text(font_, font_.fit(say, 19 * u, width), r.x + 22 * u, r.y + 75 * u, 19 * u, color);
            const bool can = !v.update.busy();
            c.round_rect(b, b.h / 2, can && pressed(Hit::CheckUpdate, 0) ? kTilePressed : kTileInset);
            c.round_rect_stroke(b, b.h / 2, 1.5f * u, can ? kAccent : kText.alpha(0.08f));
            c.text(font_, label, b.cx(), b.cy() + 8 * u, 22 * u, can ? kText : kTextOff, false, Canvas::Align::Center);
            hits.push_back({b, Hit::CheckUpdate, 0, true});
            y = r.bottom() + 24 * u;
        }
        if (v.update.offered()) {
            using Phase = UpdateState::Phase;
            const float line = 30 * u, button_h = 70 * u, width = inner - 44 * u;
            std::string say = "当前版本 " CARPLAY_VERSION "，更新会中断几秒";
            Color color = kTextDim;
            switch (v.update.phase) {
                case Phase::Downloading: say = "下载时可以继续使用 CarPlay"; break;
                case Phase::Restarting: say = "马上会自动重新打开"; break;
                case Phase::NotParked: say = "请挂 P 挡后再更新"; color = kAmber; break;
                case Phase::InCall: say = "通话中，挂断后再更新"; color = kAmber; break;
                case Phase::Failed: say = "更新没有完成，请检查车机网络，稍后再试"; color = kAmber; break;
                default: break;
            }
            const RectF r{pad, y, inner, (52 + 14) * u + line * v.update.notes.size() + line + button_h + 40 * u};
            c.round_rect(r, 18 * u, kTile);
            c.round_rect_stroke(r, 18 * u, 2.5f * u, kAccent);
            const float x = r.x + 22 * u;
            c.text(font_, "发现新版本 " + v.update.version, x, r.y + 44 * u, 26 * u, kText, true);
            float ry = r.y + 62 * u;
            for (const auto& note : v.update.notes) {
                c.circle(x + 4 * u, ry + 14 * u, 3 * u, kAccent);
                c.text(font_, font_.fit(note, 20 * u, width - 18 * u), x + 18 * u, ry + 21 * u, 20 * u, kText);
                ry += line;
            }
            c.text(font_, font_.fit(say, 19 * u, width), x, ry + 22 * u, 19 * u, color);
            ry += line + 16 * u;
            const RectF b{x, ry, width, button_h};
            const bool can = !v.update.busy();
            if (!can) c.round_rect(b, b.h / 2, kTileInset);
            else if (pressed(Hit::Update, 0)) c.round_rect(b, b.h / 2, kAccentTo);
            else c.round_rect(b, b.h / 2, kAccentFrom, kAccentTo);
            c.text(font_, v.update.phase == Phase::Downloading ? (v.update.percent > 0 ? "正在下载 " + std::to_string(v.update.percent) + "%" : std::string("正在下载…")) : v.update.phase == Phase::Restarting ? "正在安装…" : "立即更新",
                   b.cx(), b.cy() + 9 * u, 25 * u, can ? kText : kTextOff, false, Canvas::Align::Center);
            hits.push_back({b, Hit::Update, 0, true});
            y = r.bottom() + 24 * u;
        }
        {
            const float row = 88 * u;
            const RectF r{pad, y, inner, 3 * row};
            c.round_rect(r, 18 * u, kTile);
            switch_row({r.x, r.y, r.w, row}, "倒车后自动恢复", "倒车画面关闭后，重新打开 CarPlay", v.draft.reverse_restore,
                       Hit::ReverseRestore);
            switch_row({r.x, r.y + row, r.w, row}, "接管车机媒体", "暂停车机音乐，方向盘控制手机", v.draft.media_panel,
                       Hit::MediaPanel);
            switch_row({r.x, r.y + 2 * row, r.w, row}, "收起后保持刷新", "展开就是最新画面，多占一点资源", v.draft.bg_render,
                       Hit::BgRender);
            for (int i = 1; i < 3; ++i) {
                c.line(r.x + 22 * u, r.y + i * row, r.right() - 22 * u, r.y + i * row, 1.5f, kLine);
            }
            y = r.bottom() + 24 * u;
        }
        if (v.feedback_offered) {
            const float tile_h = 66 * u, gap = 12 * u, line = 28 * u, button_h = 70 * u;
            const bool sending = v.report == Report::Sending, taken = v.report == Report::Taken;
            const bool refused = v.report == Report::Failed && v.report_result.refused != FeedbackResult::Refused::No;
            section("问题反馈");
            const RectF r{pad, y, inner, 2 * tile_h + gap + 2 * line + button_h + 66 * u};
            c.round_rect(r, 18 * u, kTile);
            {
                const float x = r.x + 22 * u, width = r.w - 44 * u, tw = (width - 2 * gap) / 3;
                float ry = r.y + 20 * u;
                for (int i = 0; i < kFeedbackKindCount; ++i) {
                    const RectF t{x + (i % 3) * (tw + gap), ry + (i / 3) * (tile_h + gap), tw, tile_h};
                    c.round_rect(t, 16 * u, pressed(Hit::FeedbackKind, i) && !sending ? kTilePressed : kTileInset);
                    if (i == v.feedback_kind) chosen(c, t, 16 * u, u);
                    else c.round_rect_stroke(t, 16 * u, 1.2f * u, kText.alpha(0.08f));
                    c.text(font_, kFeedbackKinds[i].label, t.cx(), t.cy() + 8 * u, 23 * u, kText, false, Canvas::Align::Center);
                    hits.push_back({t, Hit::FeedbackKind, i, true});
                }
                ry += 2 * tile_h + gap + 14 * u;

                std::string first = "上传时会收集最近 30 分钟的运行日志，", second = "包含手机名称和连接记录，用于排查问题";
                Color color = kTextDim;
                if (taken) {
                    using Log = FeedbackResult::Log;
                    first = "反馈已收到，编号 " + v.report_result.number;
                    second = v.report_result.log == Log::Sent ? "谢谢，追问进展时请提供这个编号"
                           : v.report_result.log == Log::Full ? "今天的日志名额已满，这次只提交了问题类型"
                                                             : "日志没有传上去，这次只提交了问题类型";
                    color = kGreen;
                } else if (refused) {
                    first = v.report_result.refused == FeedbackResult::Refused::Car ? "今天已经反馈过了" : "今天的反馈已满";
                    second = v.report_result.refused == FeedbackResult::Refused::Car ? "每台车每天可以反馈一次，请明天再试" : "请明天再试";
                    color = kAmber;
                } else if (v.report == Report::Failed) {
                    first = "暂时传不上去";
                    second = "请检查车机网络，稍后再试";
                    color = kAmber;
                }
                c.text(font_, first, x, ry + 20 * u, 19 * u, color);
                c.text(font_, second, x, ry + line + 20 * u, 19 * u, kTextDim);
                ry += 2 * line + 14 * u;

                const RectF b{x, ry, width, button_h};
                const bool can = v.feedback_kind >= 0 && !sending && !taken && !refused;
                if (!can) c.round_rect(b, b.h / 2, kTileInset);
                else if (pressed(Hit::SendFeedback, 0)) c.round_rect(b, b.h / 2, kAccentTo);
                else c.round_rect(b, b.h / 2, kAccentFrom, kAccentTo);
                c.text(font_, sending ? "正在上传…" : taken ? "已提交" : refused ? "明天再试" : v.feedback_kind < 0 ? "请先选择问题类型" : "确认上传",
                       b.cx(), b.cy() + 9 * u, 25 * u, can ? kText : kTextOff, false, Canvas::Align::Center);
                hits.push_back({b, Hit::SendFeedback, 0, true});
            }
            y = r.bottom() + 24 * u;
        }
        if (!v.update_offered) {
            c.text(font_, "软件版本 " CARPLAY_VERSION, w / 2, y + 16 * u, 18 * u, kTextDim, false, Canvas::Align::Center);
            y += 30 * u;
        }
    }
    out.content_h = y - top;
    const float content_h = out.content_h;

    if (content_h > body.h + 1) {
        const float track = body.h - 12, bar = std::max(48.0f, track * body.h / content_h);
        const float pos = v.scroll / (content_h - body.h) * (track - bar);
        c.round_rect({w - 11 * u, body.y + 6 + pos, 5 * u, bar}, 2.5f * u, kText.alpha(0.25f));
    }
    c.reset_clip();
    return out;
}

} // namespace carplay
