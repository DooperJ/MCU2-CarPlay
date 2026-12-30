#pragma once

#include "airplay/hid.h"
#include "app/feedback.h"
#include "app/self_check.h"
#include "app/updater.h"
#include "common/link_phase.h"
#include "config/phone_book.h"
#include "config/settings.h"
#include "ui/canvas.h"

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace carplay {

enum class ApplyResult { Failed, Saved, Applied, Restarting };

struct UiActions {
    // Persist the settings and, if a phone is connected, reconnect it with them.
    std::function<ApplyResult(const Settings&)> apply;
    // Empty = keep that pairing.
    std::function<void(const std::string& wired_id, const std::string& wireless_id)> forget_phone;
    // Make the car visible to a new wireless phone, or stop that.
    std::function<void(bool on)> pair_wireless;
    // Call the paired phone now. call_unanswered() if it does not answer.
    std::function<void()> connect_wireless;
    // Switch the car's Wi-Fi on. wifi_stays_off() if that does not work.
    std::function<void()> switch_wifi_on;
    // Full screen allowed at all; and show it (or the card) now and from now on.
    std::function<void(bool allowed, bool full)> set_fullscreen;
    // Report a problem, a name from kFeedbackKinds. feedback_done() follows. Unset: not offered.
    std::function<void(const std::string& kind)> send_feedback;
    // Install the version set_update() has told of. set_update() follows.
    std::function<void()> install_update;
    // Look for a new version now. set_update() follows. Unset: neither is offered.
    std::function<void()> check_update;
};

// Waiting page and settings drawer: state, layout, touch handling and drawing (into memory;
// UiCompositor puts the result on screen). State setters and on_touch may be called from any
// thread; prepare() belongs to the render thread.
class AppUi {
public:
    enum class Page {
        WaitingUsb, WaitingTrust, Connecting, Applying, Failed,
        WaitingAny,         // the cable or the paired phone over the air, whichever comes first
        WaitingBluetooth,   // the car's Bluetooth service is not ready yet
        WirelessNoPhone,    // wireless is on, but there is no phone for it yet
        WirelessPairing,
        WirelessConnecting,
        WirelessUnavailable,
        FactoryPaired,      // the phone has to be removed from the car's own Bluetooth first
        Problem,            // one that blocks: nothing else is offered
    };
    enum class Hit {
        None, OpenSettings, Done, Tab, FullscreenOn, Layout, Connection, Size, Dock, Fps, Codec, PairWireless, ConnectWireless, SwitchWifiOn, TogglePhone,
        ForgetWired, ForgetWireless, ForgetAll, // index = phone
        ReverseRestore, BgRender, MediaPanel, ToggleStatus, FeedbackKind, SendFeedback, Update, CheckUpdate, Apply, CloseNote
    };

    // The pages of the drawer; index of Hit::Tab.
    enum class Tab { Connection, Picture, More };

    struct HitBox {
        RectF rect;
        Hit id = Hit::None;
        int index = 0;
        bool scrolls = false; // moves with the drawer's content
    };

    struct Dot {
        float x = 0, y = 0, radius = 0;
        Color color;
        float ring = 0;    // stroke width; 0 = filled
        float stretch = 0; // half length added to the left and right: a pill instead of a circle
    };

    // What to put on screen this frame, bottom to top. Canvases stay valid until the next call.
    struct Frame {
        const Canvas* page = nullptr; // full window, opaque; null while video is showing
        bool page_changed = false;
        Page page_kind = Page::WaitingUsb;
        std::vector<Dot> dots; // animated accents and press feedback on the page, window pixels
        float dim = 0;         // black veil over everything left of/behind the drawer
        const Canvas* panel = nullptr;
        bool panel_changed = false;
        RectF panel_rect; // window pixels, includes the slide animation
        const Canvas* alert = nullptr; // a message on top of everything, also of CarPlay
        bool alert_changed = false;
        RectF alert_rect;
    };

    AppUi(std::string font_path, UiActions actions);

    void set_saved_settings(const Settings& s);
    void set_fullscreen(bool full); // changed elsewhere; keeps the rest of an open draft
    bool can_go_fullscreen() const; // switched on, and QtCar knows the app
    void set_fullscreen_available(bool on); // QtCar knows the full screen app
    void set_problems(std::vector<carplay::Problem> problems); // see SelfCheck
    void set_phase(LinkPhase p); // the cable
    void set_blocked_phone(std::string name); // whom LinkPhase::Blocked is about
    void set_car_name(std::string name);      // what phones list the car as, for the same page
    void set_wireless(const WirelessStatus& s);
    // The ids of the pairings in use right now: the phone on the cable, and the one connected (or
    // being connected) over the air. Those cannot be forgotten.
    void set_phones(std::vector<PairedPhone> phones, std::string wired_in_use, std::string wireless_in_use = "");
    void set_session(bool active, const std::string& phone_name, int fps, LinkKind link = LinkKind::Wired);
    void set_video_info(const std::string& codec);
    void set_in_call(bool in_call);
    void call_unanswered(); // after UiActions::connect_wireless
    void wifi_stays_off();  // after UiActions::switch_wifi_on
    void feedback_done(const FeedbackResult& r); // after UiActions::send_feedback
    void set_update(const UpdateState& s);
    void show_notice(std::string text); // for a moment, at the foot of the drawer
    void show_alert(std::string text);  // for some seconds, on top of whatever is showing
    // CarPlay shares a 2.4 GHz channel with the car's Wi-Fi: says so until the user closes it or it is
    // over. Another number = another time, to be shown again; 0 = not (any more).
    void set_slow_wifi(int time);

    void open_panel();
    void close_panel();
    // True while touches belong to our UI instead of the phone.
    bool wants_touch() const;
    // A touch that begins here is for the message on top of the picture, wherever it goes then.
    bool on_note(const HidTouchContact& c) const;
    // True while an alert has to be on screen, also over a CarPlay picture that does not change.
    bool has_alert(uint64_t now_ms) const;
    // Contacts in view-area pixels, as produced by TouchInput. Empty = gesture cancelled.
    void on_touch(const std::vector<HidTouchContact>& contacts);

    Frame prepare(int win_w, int win_h, bool has_video, uint64_t now_ms);

    std::vector<HitBox> hit_boxes_for_test() const; // window pixels

private:
    enum class Report { Choosing, Sending, Taken, Failed };
    struct PageView {
        int w = 0, h = 0;
        Page page = Page::WaitingUsb;
        WirelessStatus pairing;  // only filled in for WirelessPairing
        bool first_time = false; // no phone has been connected by cable yet: explain it
        std::string notice;
        std::string phone, car;  // FactoryPaired
        bool on_cable = false;   // FactoryPaired: it is the one on the cable
        WirelessIssue issue = WirelessIssue::None; // WirelessUnavailable
        bool calling = false;    // WaitingAny: the user asked for it
        bool switching = false;  // WirelessUnavailable, WifiOff: so did they
        carplay::Problem problem; // Page::Problem: that one. Else: one to mention, if it has lines
        bool operator==(const PageView& o) const {
            return w == o.w && h == o.h && page == o.page && pairing == o.pairing &&
                   first_time == o.first_time && notice == o.notice && phone == o.phone && car == o.car &&
                   on_cable == o.on_cable && calling == o.calling && switching == o.switching && issue == o.issue && problem == o.problem;
        }
    };
    struct PanelView {
        int w = 0, h = 0;
        Settings draft;
        std::vector<PairedPhone> phones;
        std::string wired_in_use, wireless_in_use;
        std::string expanded; // key of the opened phone
        Hit confirm = Hit::None; // which of its buttons was tapped once
        bool guide_open = false;
        WirelessStatus wireless;
        LinkKind session = LinkKind::None;
        Hit pressed = Hit::None;
        int pressed_index = 0;
        Tab tab = Tab::Connection;
        int scroll = 0;
        bool status_open = false;
        bool feedback_offered = false;
        int feedback_kind = -1;
        Report report = Report::Choosing;
        FeedbackResult report_result;
        UpdateState update;
        bool update_offered = false;
        bool changed = false, can_apply = false; // something waits for "save"; and may be saved now
        bool full_available = false;
        std::string hint;
        std::vector<std::pair<std::string, std::string>> status;
        bool operator==(const PanelView& o) const {
            return w == o.w && h == o.h && draft == o.draft && phones == o.phones &&
                   wireless == o.wireless && session == o.session && guide_open == o.guide_open &&
                   wired_in_use == o.wired_in_use && wireless_in_use == o.wireless_in_use &&
                   expanded == o.expanded && confirm == o.confirm &&
                   pressed == o.pressed && pressed_index == o.pressed_index &&
                   scroll == o.scroll && tab == o.tab &&
                   feedback_offered == o.feedback_offered && changed == o.changed &&
                   feedback_kind == o.feedback_kind && report == o.report &&
                   update == o.update &&
                   report_result.number == o.report_result.number && report_result.log == o.report_result.log && report_result.refused == o.report_result.refused &&
                   status_open == o.status_open && can_apply == o.can_apply && full_available == o.full_available &&
                   hint == o.hint && status == o.status;
        }
    };

    Page current_page_locked(uint64_t now) const;
    PanelView panel_view_locked(int w, int h, uint64_t now) const;
    std::string hint_locked(uint64_t now) const;
    bool interrupts_locked() const; // applying the draft breaks off what is running
    bool phone_connected_locked() const { return !wired_in_use_.empty() || !wireless_in_use_.empty(); }
    void press_locked(float x, float y);
    void move_locked(float x, float y);
    const HitBox* find_hit_locked(float x, float y) const;
    void close_locked();
    void open_locked();
    bool reset_feedback_locked(); // true: there is an answer the user has not seen
    bool refused_locked() const { return report_ == Report::Failed && report_result_.refused != FeedbackResult::Refused::No; }

    struct PanelLayout {
        std::vector<HitBox> hits;
        RectF body;
        float content_h = 0;
        float phone_bottom = 0, status_bottom = 0; // of the opened cards
    };
    // A numbered guide; `active` is the step to do now, earlier ones are ticked off.
    struct Steps {
        std::vector<std::string> text;
        int active = 0;
        std::string note;
    };
    static Steps cable_steps(int active);
    static Steps pairing_steps(const WirelessStatus& s);
    static Steps forget_steps(const std::string& phone, const std::string& car, bool on_cable);
    void draw_alert(const std::string& text, bool button, int win_w, int win_h);
    bool shows_note_locked(uint64_t now) const { return slow_wifi_ != 0 && slow_wifi_ != slow_wifi_closed_ && now >= alert_until_; }
    float draw_steps(Canvas* c, const Steps& steps, float x, float y, float w, float size); // returns the height
    std::vector<HitBox> draw_page(const PageView& v, std::vector<Dot>& anchors); // returns the buttons
    PanelLayout draw_panel(const PanelView& v);
    void animate_dots(Page page, uint64_t now, std::vector<Dot>& out) const;

    Font font_; // render thread only
    UiActions actions_;

    mutable std::mutex mu_;
    // Model
    Settings saved_;
    Settings draft_;
    bool full_available_ = false;
    std::vector<carplay::Problem> problems_; // those that block first
    LinkPhase phase_ = LinkPhase::WaitingUsb;
    WirelessStatus wireless_;
    uint64_t phase_since_ = 0;
    std::string blocked_phone_;
    std::string car_name_;
    std::string alert_;
    uint64_t alert_until_ = 0;
    int slow_wifi_ = 0, slow_wifi_closed_ = 0;
    RectF note_rect_; // on screen now, window pixels; w = 0: none
    bool calling_ = false; // the user wants the phone called and has not heard back
    uint64_t calling_until_ = 0;
    uint64_t switching_until_ = 0; // the car's Wi-Fi is being switched on
    std::vector<PairedPhone> phones_;
    std::string wired_in_use_, wireless_in_use_;
    bool session_active_ = false;
    LinkKind session_link_ = LinkKind::None;
    std::string session_phone_;
    int session_fps_ = 0;
    std::string session_codec_;
    bool in_call_ = false;
    bool applying_ = false;
    bool applying_gap_seen_ = false;
    uint64_t applying_since_ = 0;
    LinkKind applying_link_ = LinkKind::None; // what is being reconnected
    std::string notice_;
    uint64_t notice_until_ = 0;
    std::string expanded_;
    Hit confirm_ = Hit::None;
    uint64_t confirm_until_ = 0;
    bool guide_open_ = false; // wireless was just switched on and there is no phone for it yet
    bool status_open_ = false;
    int feedback_kind_ = -1; // index in kFeedbackKinds
    Report report_ = Report::Choosing;
    FeedbackResult report_result_;
    bool feedback_seen_ = false; // the answer was on screen
    UpdateState update_;
    // Drawer and gesture
    bool panel_open_ = false;
    Tab tab_ = Tab::Connection;
    bool page_visible_ = true;
    float scroll_ = 0;
    enum class ScrollTo { None, Phone, Status } scroll_to_ = ScrollTo::None;
    bool touching_ = false;
    bool dragging_ = false;
    float down_x_ = 0, down_y_ = 0, last_x_ = 0, last_y_ = 0, scroll_at_down_ = 0;
    Hit pressed_ = Hit::None;
    int pressed_index_ = 0;
    // Geometry of what is on screen
    int win_w_ = 0, win_h_ = 0;
    RectF panel_rect_, body_rect_;
    float content_h_ = 0;
    std::vector<HitBox> page_hits_;
    std::vector<HitBox> panel_hits_;

    // Render thread only
    Canvas page_canvas_, panel_canvas_, alert_canvas_;
    std::string drawn_alert_;
    int drawn_alert_w_ = 0, drawn_alert_h_ = 0; // of the window
    PageView drawn_page_;
    PanelView drawn_panel_;
    std::vector<Dot> dot_anchors_;
    bool page_drawn_ = false, panel_drawn_ = false;
    float panel_pos_ = 0; // 0 closed .. 1 open
    uint64_t last_prepare_ = 0;
    int seen_w_ = 0, seen_h_ = 0;
    uint64_t size_since_ = 0;
};

} // namespace carplay
