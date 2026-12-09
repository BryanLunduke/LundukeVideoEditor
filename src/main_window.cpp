// SPDX-License-Identifier: GPL-3.0-or-later

#include "main_window.hpp"

#ifndef LVE_VERSION
#define LVE_VERSION "0.1.0"
#endif

namespace {

void placeholder(Gtk::Frame &frame, Gtk::Label &label, const char *title, const char *text) {
    frame.set_label(title);
    frame.set_shadow_type(Gtk::SHADOW_IN);
    label.set_text(text);
    label.set_line_wrap(true);
    label.set_justify(Gtk::JUSTIFY_CENTER);
    label.get_style_context()->add_class("dim-label");
    frame.add(label);
}

}  // namespace

MainWindow::MainWindow() {
    set_title("Lunduke Video Editor");
    set_default_size(1280, 800);

    add_action("quit", [this] { hide(); });
    add_action("about", [this] { show_about(); });
    build_menu();

    placeholder(media_frame_, media_label_, "Media", "Imported video, audio and images.");
    placeholder(preview_frame_, preview_label_, "Preview", "Live preview of the timeline.");
    placeholder(inspector_frame_, inspector_label_, "Inspector", "Clip, Text and Effects.");
    placeholder(timeline_frame_, timeline_label_, "Timeline", "Video, overlay and audio tracks.");

    media_frame_.set_size_request(260, -1);
    inspector_frame_.set_size_request(260, -1);
    timeline_frame_.set_size_request(-1, 220);

    top_right_.pack1(preview_frame_, true, false);
    top_right_.pack2(inspector_frame_, false, false);
    top_left_.pack1(media_frame_, false, false);
    top_left_.pack2(top_right_, true, false);
    vertical_.pack1(top_left_, true, false);
    vertical_.pack2(timeline_frame_, false, false);

    root_.pack_start(menubar_, Gtk::PACK_SHRINK);
    root_.pack_start(vertical_, Gtk::PACK_EXPAND_WIDGET);
    root_.pack_start(status_, Gtk::PACK_SHRINK);
    status_.push("Lunduke Video Editor " LVE_VERSION ": nothing to edit yet.");
    add(root_);
    show_all_children();
}

void MainWindow::build_menu() {
    auto file = Gtk::manage(new Gtk::MenuItem("_File", true));
    auto file_menu = Gtk::manage(new Gtk::Menu());
    auto quit = Gtk::manage(new Gtk::MenuItem("_Quit", true));
    gtk_actionable_set_action_name(GTK_ACTIONABLE(quit->gobj()), "win.quit");
    file_menu->append(*quit);
    file->set_submenu(*file_menu);

    auto help = Gtk::manage(new Gtk::MenuItem("_Help", true));
    auto help_menu = Gtk::manage(new Gtk::Menu());
    auto about = Gtk::manage(new Gtk::MenuItem("_About", true));
    gtk_actionable_set_action_name(GTK_ACTIONABLE(about->gobj()), "win.about");
    help_menu->append(*about);
    help->set_submenu(*help_menu);

    menubar_.append(*file);
    menubar_.append(*help);
}

void MainWindow::show_about() {
    Gtk::AboutDialog dialog;
    dialog.set_transient_for(*this);
    dialog.set_program_name("Lunduke Video Editor");
    dialog.set_version(LVE_VERSION);
    dialog.set_comments("A simple, fast video editor for LCOS.");
    dialog.set_copyright("Copyright \u00a9 2026 Bryan Lunduke");
    dialog.set_license_type(Gtk::LICENSE_GPL_3_0);
    dialog.set_logo_icon_name("org.lunduke.LundukeVideoEditor");
    dialog.set_website("https://github.com/BryanLunduke/LundukeVideoEditor");
    dialog.run();
}
