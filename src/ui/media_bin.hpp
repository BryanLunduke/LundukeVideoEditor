// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "../editor.hpp"
#include <gtkmm.h>

class MediaBin : public Gtk::Box {
public:
    explicit MediaBin(Editor &editor);
    void refresh();
    sigc::signal<void(std::string)> signal_activate;  // place on the timeline
    sigc::signal<void()> signal_import;
private:
    void rebuild();
    Editor &editor_;
    Gtk::Notebook tabs_;
    Gtk::ScrolledWindow media_scroll_, titles_scroll_, transitions_scroll_;
    Gtk::FlowBox media_box_, titles_box_;
    Gtk::ListBox transitions_box_;
    Gtk::SearchEntry search_;
    Gtk::Button add_;
    sigc::connection changed_, media_;
};
