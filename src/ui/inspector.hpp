// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The inspector: Clip (size and position, sound, how the clip starts),
// Text (shown for titles: looks, colours, font, position, animation) and
// Effects (a gallery of previews, then the clip's effects as cards).

#include "../editor.hpp"
#include "colour_panel.hpp"
#include "widgets.hpp"

#include <gtkmm.h>

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include "lru_cache.hpp"

#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

class Inspector : public Gtk::Box {
public:
    explicit Inspector(Editor &editor);
    ~Inspector() override;
    void show_clip_tab() { show_page("clip"); }
    void show_text_tab() { show_page("text"); }
    void show_effects_tab() { show_page("effects"); }
    void show_colour_tab() { show_page("colour"); }
    ColourPanel &colour() { return *colour_; }
    // Simple mode hides the Colour tab (grade, LUT, interpret footage).
    void set_simple_mode(bool on);
    bool simple_mode() const { return simple_; }
    void set_compact(bool on);
    sigc::signal<void(bool)> signal_compare;  // Before / After
    sigc::signal<void(lve::TransitionType)> signal_transition;  // "Starts with" picked
    sigc::signal<void()> signal_freeze;                         // "Freeze Frame" pressed
    sigc::signal<void()> signal_caption_style;                  // "Caption Style…" pressed
    // Add an effect to the selected clip (menus use it too).
    void add_effect(const std::string &type);
    // Analyse the selected clip's audio off the UI thread and set its gain.
    void normalize_clip();

private:
    void show_page(const std::string &id);
    void reveal_page();
    void sync();
    void sync_effects();
    void sync_gallery();
    bool render_next_thumb();
    void build_clip_tab();
    void build_text_tab();
    void build_effects_tab();
    // Change the selected clip. Undo step per call unless a drag is active.
    void change(const std::string &label, const std::function<void(lve::Project &, lve::Clip &)> &fn,
                bool merge = true);
    void queue_title_text();
    bool flush_title_text();
    // A scale whose drag is one undo step.
    void bind_drag(Gtk::Range &r, const std::string &label);
    Gtk::SpinButton *spin(double lo, double hi, double step, int digits);

    Editor &editor_;
    bool syncing_ = false;
    int shown_clip_ = 0;
    std::string effects_sig_;

    Segmented tabs_;
    Gtk::ToggleButton *text_tab_ = nullptr, *colour_tab_ = nullptr;
    Gtk::Stack stack_;
    ColourPanel *colour_ = nullptr;
    bool simple_ = false;

    // Clip tab.
    Gtk::Box clip_box_{Gtk::ORIENTATION_VERTICAL, 10};
    Gtk::Box clip_empty_{Gtk::ORIENTATION_VERTICAL, 8};
    Gtk::Box clip_head_{Gtk::ORIENTATION_VERTICAL, 2};
    glyph::Icon *kind_icon_ = nullptr;
    Gtk::Label clip_kind_, clip_info_, clip_times_;
    Gtk::Entry name_;
    Card size_card_{"Size and position"};
    Segmented fit_seg_;
    Gtk::Grid xf_grid_;
    Gtk::SpinButton *x_ = nullptr, *y_ = nullptr, *scale_ = nullptr, *rot_ = nullptr;
    NumberSlider opacity_{"Opacity", 0, 100, 1, 0, "%"};
    Card speed_card_{"Speed"};
    NumberSlider speed_{"Speed", 25, 400, 5, 0, "%"};
    Gtk::Label speed_note_;
    Gtk::ComboBoxText smooth_;
    Gtk::Label smooth_note_;
    Gtk::Button *freeze_btn_ = nullptr;
    // Keyframes ("Animate"): one row per property.
    Card anim_card_{"Animate"};
    Gtk::Label anim_note_;
    struct KeyRow {
        std::string prop;
        Gtk::Label *label = nullptr;
        Gtk::Button *diamond = nullptr, *prev = nullptr, *next = nullptr, *clear = nullptr;
        Gtk::SpinButton *value = nullptr;
        double factor = 1;  // shown value = stored * factor
    };
    std::vector<KeyRow> key_rows_;
    void build_anim_card();
    void sync_anim();
    void key_edit(const std::string &prop, const std::string &label,
                  const std::function<bool(lve::Clip &, lve::Micros)> &fn);
    Card sound_card_{"Sound"};
    NumberSlider volume_{"Volume", 0, 400, 1, 0, "%"};  // 400 % = +12 dB
    NumberSlider pan_{"Pan", -100, 100, 1, 0, "%"};
    Gtk::Button *norm_btn_ = nullptr;
    Gtk::CheckButton voice_track_{"Dialogue / voice track"};
    Gtk::CheckButton duck_track_{"Duck under dialogue"};
    Gtk::Box link_row_{Gtk::ORIENTATION_HORIZONTAL, 6};
    Gtk::Label link_note_;
    Gtk::Button *link_btn_ = nullptr;
    std::thread norm_thread_;
    Glib::Dispatcher norm_dispatch_;
    std::mutex norm_mutex_;
    int norm_clip_ = 0;
    double norm_gain_ = 1;
    bool norm_busy_ = false;
    Card start_card_{"Starts with"};
    Gtk::ComboBoxText start_type_;
    Gtk::SpinButton *xfade_ = nullptr;
    Gtk::Label start_note_;

    // Text tab.
    Gtk::Box text_box_{Gtk::ORIENTATION_VERTICAL, 10};
    Gtk::Label text_empty_;
    Gtk::Box text_controls_{Gtk::ORIENTATION_VERTICAL, 10};
    Gtk::Widget *words_card_ = nullptr;
    Card caption_card_{"Caption"};
    Gtk::TextView text_;
    sigc::connection title_flush_;
    std::string pending_title_;
    int pending_title_clip_ = 0;
    Gtk::ComboBoxText font_;
    Gtk::SpinButton *size_ = nullptr, *outline_w_ = nullptr, *pad_ = nullptr, *tx_ = nullptr, *ty_ = nullptr;
    Gtk::ToggleButton bold_, italic_;
    Segmented align_;
    Gtk::ComboBoxText position_, anim_in_, anim_out_;
    Gtk::ColorButton color_, outline_, box_color_, accent_;
    Gtk::CheckButton shadow_{"Drop shadow"}, box_{"Box behind text"}, accent_on_{"Accent bar"};

    // Effects tab.
    Gtk::Box fx_box_{Gtk::ORIENTATION_VERTICAL, 8};
    Gtk::Label fx_title_;
    Gtk::ToggleButton *compare_ = nullptr;
    Gtk::FlowBox gallery_;
    Gtk::Box fx_list_{Gtk::ORIENTATION_VERTICAL, 8};
    struct FxCard {
        std::string type;
        Gtk::ToggleButton *eye = nullptr;
        std::vector<std::pair<std::string, NumberSlider *>> sliders;
    };
    std::vector<FxCard> fx_cards_;
    struct Thumb {
        std::string type;
        Gtk::Image *image = nullptr;
    };
    std::vector<Thumb> thumbs_;
    LruCache<std::string, Glib::RefPtr<Gdk::Pixbuf>> thumb_cache_{200};  // key: clip look|type
    std::string gallery_sig_;
    std::size_t thumb_next_ = 0;
    sigc::connection thumb_idle_;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
    // Perf round 1 (item 2): effect thumbnails are rendered on a worker
    // from one decoded frame of the clip (one compositor, the effect
    // swapped between renders) and handed back through a Dispatcher.
    struct ThumbItem {
        std::string type, key;
        lve::Micros t = 0;
    };
    struct ThumbJob {
        std::uint64_t gen = 0;
        lve::Project project;  // the clip alone
        int clip = 0;
        std::vector<ThumbItem> items;
    };
    struct ThumbDone {
        std::uint64_t gen = 0;
        std::string type, key;
        int w = 0, h = 0;
        std::vector<std::uint8_t> rgba;
    };
    void thumb_worker();
    void thumbs_ready();
    std::thread thumb_thread_;
    std::mutex thumb_mutex_;
    std::condition_variable thumb_cv_;
    std::optional<ThumbJob> thumb_job_;
    std::vector<ThumbDone> thumb_done_;
    std::uint64_t thumb_gen_ = 0;
    bool thumb_quit_ = false;
    Glib::Dispatcher thumb_dispatch_;
};
