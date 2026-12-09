// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <gtkmm.h>

#include "main_window.hpp"

class App : public Gtk::Application {
public:
    static Glib::RefPtr<App> create();
    void set_spike(const SpikeOptions &spike) { spike_ = spike; }

protected:
    App();

    void on_startup() override;
    void on_activate() override;

private:
    void ensure_window();
    void install_icon();
    void install_accels();
    MainWindow *window_ = nullptr;
    SpikeOptions spike_;
};
