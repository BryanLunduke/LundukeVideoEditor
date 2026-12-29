// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The media bin: Media (imported clips as 16:9 tiles that scrub on hover),
// Titles (rendered previews of the title presets) and Transitions (A to B
// previews). Everything drags onto the timeline; double-click adds it at
// the playhead (transitions: to the selected clip's start).

#include "../editor.hpp"
#include "widgets.hpp"

#include <gtkmm.h>

#include "lru_cache.hpp"

#include <map>
#include <memory>
#include <string>
#include <vector>

class MediaBin : public Gtk::Box {
public:
    explicit MediaBin(Editor &editor);
    ~MediaBin() override;
    void refresh();
    // Tests: tile identity and rebuild counts.
    Gtk::Widget *tile_widget(const std::string &path) const;
    int full_rebuilds() const { return full_rebuilds_; }
    int tiles_created() const { return tiles_created_; }
    void reset_perf_counters() {
        full_rebuilds_ = 0;
        tiles_created_ = 0;
    }
    void set_compact(bool on);
    sigc::signal<void(std::string)> signal_activate;  // place on the timeline
    sigc::signal<void(std::string)> signal_source;    // FW6: open in the source monitor
    sigc::signal<void()> signal_import;
    sigc::signal<void(std::string)> signal_locate;  // find a missing file
    sigc::signal<void(std::string)> signal_remove;  // take it out of the project

    // Tests: current folder, view and sort.
    int current_folder() const { return folder_; }
    bool list_view() const { return list_; }
    std::string sort_key() const { return sort_; }

protected:
    void get_preferred_height_vfunc(int &minimum_height, int &natural_height) const override;
    void get_preferred_height_for_width_vfunc(int width, int &minimum_height, int &natural_height) const override;
    void on_size_allocate(Gtk::Allocation &allocation) override;

private:
    void rebuild();
    void rebuild_full();
    void rebuild_incremental();
    void show_media_view(bool empty);
    void attach_media_child(Gtk::Widget &child);
    void reveal_stack_page();
    void apply_tile_density();
    void fit_stack_in_bin();
    void drop_tile(const std::string &path);
    void remember_tile(const std::string &path, Gtk::Widget *w);
    void rebuild_folders();
    void build_titles();
    void build_transitions();
    Gtk::Widget *make_tile(const lve::MediaItem &m);
    Gtk::Widget *make_list_row(const lve::MediaItem &m);
    Gtk::Widget *make_folder_tile(const lve::MediaFolder &f);
    Glib::RefPtr<Gdk::Pixbuf> strip_for(const std::string &path, lve::ThumbStrip &info);
    void make_draggable(Gtk::Widget &w, const std::string &payload);
    void make_folder_drop(Gtk::Widget &w, int folder);
    bool visible_item(const lve::MediaItem &m, const Glib::ustring &q) const;
    std::vector<lve::MediaItem> shown_items() const;
    void prompt_new_folder();
    void prompt_rename_folder(int id);

    Editor &editor_;
    Segmented tabs_;
    Gtk::Stack stack_;
    Gtk::Box media_page_{Gtk::ORIENTATION_VERTICAL, 6};
    Gtk::Box empty_{Gtk::ORIENTATION_VERTICAL, 8};
    Gtk::ScrolledWindow media_scroll_, titles_scroll_, transitions_scroll_;
    Gtk::FlowBox media_box_, titles_box_, transitions_box_;
    Gtk::ListBox media_list_;
    Gtk::SearchEntry search_;
    Gtk::Box tools_{Gtk::ORIENTATION_HORIZONTAL, 4};
    Gtk::Box folders_{Gtk::ORIENTATION_HORIZONTAL, 4};
    Gtk::Box *filters_ = nullptr;
    Gtk::ComboBoxText sort_box_;
    Gtk::ComboBoxText filter_box_;
    Gtk::ToggleButton *fav_btn_ = nullptr;
    Gtk::ToggleButton *list_btn_ = nullptr;
    Gtk::Button *folder_btn_ = nullptr;
    Gtk::Button *up_btn_ = nullptr;
    Gtk::Label crumb_;
    Gtk::Label *empty_hint_ = nullptr;
    Gtk::Widget *empty_icon_ = nullptr;
    std::string signature_;    // rebuild tiles only when the media list changes
    std::string selected_;     // path of the selected tile
    LruCache<std::string, std::pair<Glib::RefPtr<Gdk::Pixbuf>, lve::ThumbStrip>> strips_{0, std::size_t(32) << 20};
    sigc::connection changed_, media_, media_update_;
    std::map<std::string, Gtk::Widget *> tiles_;
    std::map<std::string, std::string> tile_stamp_;
    std::string view_signature_;
    int full_rebuilds_ = 0;
    int tiles_created_ = 0;
    Gtk::Menu menu_;
    void tile_menu(const std::string &path, GdkEventButton *e);
    void folder_menu(int id, GdkEventButton *e);
    int folder_ = 0;
    bool list_ = false;
    bool favorites_only_ = false;
    int label_filter_ = 0;
    std::string sort_ = "name";
    bool compact_ = false;
    bool media_view_idle_ = false;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};
