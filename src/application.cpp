// SPDX-License-Identifier: GPL-3.0-or-later

#include "application.hpp"

#include "engine/analyzer.hpp"
#include "ui/theme.hpp"

#include <gdk/gdkx.h>
#include <gdkmm/pixbuf.h>

#include <cstdio>
#include <cstdlib>

#ifndef LVE_ICON_INSTALLED
#define LVE_ICON_INSTALLED ""
#endif

Glib::RefPtr<App> App::create() {
    return Glib::RefPtr<App>(new App());
}

App::App() : Gtk::Application("org.lunduke.LundukeVideoEditor", Gio::APPLICATION_NON_UNIQUE) {}

App::~App() {
    if (prune_thread_.joinable())
        prune_thread_.join();
}

void App::on_startup() {
    Gtk::Application::on_startup();
    Glib::set_application_name("Lunduke Video Editor");
    Glib::set_prgname("lunduke-video-editor");
    // gtk_init capitalizes the program class. The desktop file's
    // StartupWMClass is the lowercase name, so set it again before the window.
    gdk_set_program_class("lunduke-video-editor");

    GdkDisplay *display = gdk_display_get_default();
    if (!display || !GDK_IS_X11_DISPLAY(display)) {
        std::fprintf(stderr, "lunduke-video-editor: an X11 display is required (XLibre).\n");
        std::exit(1);
    }

    theme::apply();
    // Review-1 M3 / 6A: prune the disk cache off the UI thread so the
    // window can appear immediately. New writes have a current mtime, so
    // they are not removed; unlink of an open file is safe on Linux.
    prune_thread_ = std::thread([] { lve::prune_cache(30); });
    install_icon();
    install_accels();
}

void App::on_activate() {
    ensure_window();
    window_->present();
}

void App::ensure_window() {
    if (window_)
        return;
    window_ = new MainWindow(options_);
    add_window(*window_);
    window_->signal_hide().connect([this] {
        if (!window_)
            return;
        MainWindow *window = window_;
        window_ = nullptr;
        // Delete after hide() returns, not inside the hide signal.
        Glib::signal_idle().connect_once([window] { delete window; });
    });
}

void App::install_icon() {
    const char *installed = LVE_ICON_INSTALLED;
    if (installed[0] != '\0' && Glib::file_test(installed, Glib::FILE_TEST_EXISTS)) {
        try {
            auto pixbuf = Gdk::Pixbuf::create_from_file(installed, 128, 128, true);
            Gtk::Window::set_default_icon(pixbuf);
            return;
        } catch (const Glib::Error &error) {
            std::fprintf(stderr, "lunduke-video-editor: icon %s: %s\n", installed, error.what().c_str());
        }
    }
    Gtk::Window::set_default_icon_name("org.lunduke.LundukeVideoEditor");
}

void App::install_accels() {
    // Single keys (Space, S, Delete, ...) are handled by the window so they
    // never fire while typing in a text field.
    set_accels_for_action("win.about", {"F1"});
    set_accels_for_action("win.quit", {"<Primary>q"});
    set_accels_for_action("win.new", {"<Primary>n"});
    set_accels_for_action("win.open", {"<Primary>o"});
    set_accels_for_action("win.save", {"<Primary>s"});
    set_accels_for_action("win.save-as", {"<Primary><Shift>s"});
    set_accels_for_action("win.import", {"<Primary>i"});
    set_accels_for_action("win.export", {"<Primary>e"});
    set_accels_for_action("win.scopes", {"<Primary><Shift>u"});
    set_accels_for_action("win.focus-mode", {"<Primary><Shift>f"});
    set_accels_for_action("win.copy-grade", {"<Primary><Alt>c"});
    set_accels_for_action("win.paste-grade", {"<Primary><Alt>v"});
    set_accels_for_action("win.undo", {"<Primary>z"});
    set_accels_for_action("win.redo", {"<Primary><Shift>z", "<Primary>y"});
    set_accels_for_action("win.toggle-link", {"<Primary>l"});
    set_accels_for_action("win.command-search", {"<Primary>k"});
    set_accels_for_action("win.voice-over", {"<Primary>r"});
}
