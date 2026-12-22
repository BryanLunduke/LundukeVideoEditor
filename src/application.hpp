// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <gtkmm.h>

#include "main_window.hpp"

#include <thread>

class App : public Gtk::Application {
public:
    static Glib::RefPtr<App> create();
    ~App() override;
    void set_options(const WindowOptions &o) { options_ = o; }

protected:
    App();

    void on_startup() override;
    void on_activate() override;

private:
    void ensure_window();
    void install_icon();
    void install_accels();
    MainWindow *window_ = nullptr;
    WindowOptions options_;
    std::thread prune_thread_;
};
