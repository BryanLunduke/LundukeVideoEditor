// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <gtkmm.h>

// Layout A (Classic), as approved in docs/PROPOSAL.md: media bin on the left,
// preview in the middle, inspector on the right, full-width timeline below.
// The skeleton only lays out the empty panes.
class MainWindow : public Gtk::ApplicationWindow {
public:
    MainWindow();

private:
    void build_menu();
    void show_about();

    Gtk::Box root_{Gtk::ORIENTATION_VERTICAL};
    Gtk::MenuBar menubar_;
    Gtk::Paned vertical_{Gtk::ORIENTATION_VERTICAL};
    Gtk::Paned top_left_{Gtk::ORIENTATION_HORIZONTAL};
    Gtk::Paned top_right_{Gtk::ORIENTATION_HORIZONTAL};
    Gtk::Frame media_frame_;
    Gtk::Frame preview_frame_;
    Gtk::Frame inspector_frame_;
    Gtk::Frame timeline_frame_;
    Gtk::Label media_label_;
    Gtk::Label preview_label_;
    Gtk::Label inspector_label_;
    Gtk::Label timeline_label_;
    Gtk::Statusbar status_;
};
