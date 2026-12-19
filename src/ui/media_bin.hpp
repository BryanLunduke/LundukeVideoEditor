// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The media bin: Media (imported clips as 16:9 tiles that scrub on hover),
// Titles (rendered previews of the title presets) and Transitions (A to B
// previews). Everything drags onto the timeline; double-click adds it at
// the playhead (transitions: to the selected clip's start).

#include "../editor.hpp"
#include "widgets.hpp"

#include <gtkmm.h>

#include <map>
#include <string>

class MediaBin : public Gtk::Box {
public:
    explicit MediaBin(Editor &editor);
    void refresh();
    void set_compact(bool on);
    sigc::signal<void(std::string)> signal_activate;  // place on the timeline
    sigc::signal<void(std::string)> signal_source;    // FW6: open in the source monitor
    sigc::signal<void()> signal_import;
    sigc::signal<void(std::string)> signal_locate;  // find a missing file
    sigc::signal<void(std::string)> signal_remove;  // take it out of the project

private:
    void rebuild();
    void build_titles();
    void build_transitions();
    Gtk::Widget *make_tile(const lve::MediaItem &m);
    Glib::RefPtr<Gdk::Pixbuf> strip_for(const std::string &path, lve::ThumbStrip &info);
    void make_draggable(Gtk::Widget &w, const std::string &payload);

    Editor &editor_;
    Segmented tabs_;
    Gtk::Stack stack_;
    Gtk::Box media_page_{Gtk::ORIENTATION_VERTICAL, 6};
    Gtk::Box empty_{Gtk::ORIENTATION_VERTICAL, 8};
    Gtk::ScrolledWindow media_scroll_, titles_scroll_, transitions_scroll_;
    Gtk::FlowBox media_box_, titles_box_, transitions_box_;
    Gtk::SearchEntry search_;
    Gtk::Label *empty_hint_ = nullptr;
    std::string signature_;    // rebuild tiles only when the media list changes
    std::string selected_;     // path of the selected tile
    std::map<std::string, std::pair<Glib::RefPtr<Gdk::Pixbuf>, lve::ThumbStrip>> strips_;
    sigc::connection changed_, media_;
    Gtk::Menu menu_;
    void tile_menu(const std::string &path, GdkEventButton *e);
};
