// SPDX-License-Identifier: GPL-3.0-or-later
#include "theme.hpp"

#include <algorithm>
#include <cmath>

namespace theme {

namespace {

// Dark palette (board 11). Window, panels, cards, borders, text.
//   win #1c2025  panel #23282e  card #2b3138  border #12151a
//   text #e7ebf0  dim #a3adb8  field #1b1f24  hover #343b43
const char *kCss = R"CSS(
@define-color lve_win #1c2025;
@define-color lve_panel #23282e;
@define-color lve_card #2b3138;
@define-color lve_border #12151a;
@define-color lve_text #e7ebf0;
@define-color lve_dim #a3adb8;  /* review-1 V4: clear of the AA limit at 7.5 pt */
@define-color lve_field #1b1f24;
@define-color lve_hover #343b43;
@define-color lve_accent #2fb344;
@define-color lve_accent_hi #39ff14;
@define-color theme_selected_bg_color #2a8a3a;
@define-color theme_selected_fg_color #ffffff;

window, dialog, .background, messagedialog, filechooser { background-color: @lve_win; color: @lve_text; }
label { color: inherit; }
label.dim-label, .dim { color: @lve_dim; opacity: 1; }
label:disabled { color: alpha(@lve_dim, 0.6); }
*:selected, *:selected:focus, row:selected, iconview:selected { background-color: #2a8a3a; color: #ffffff; }
label selection { background-color: #2a8a3a; color: #fff; }

/* Menus, popovers, tooltips */
menubar { background-color: @lve_win; color: @lve_text; border-bottom: 1px solid @lve_border; box-shadow: none; padding: 0 4px; }
menubar > menuitem { padding: 4px 10px; color: @lve_text; }
menubar > menuitem:hover { background-color: @lve_hover; box-shadow: none; color: #fff; }
menu, .menu, .context-menu { background-color: #22272d; border: 1px solid #0d0f12; padding: 4px 0; }
menu menuitem { padding: 5px 14px; color: @lve_text; min-height: 18px; }
menu menuitem:hover { background-color: #2b5233; color: #ffffff; }
menu menuitem:disabled, menu menuitem:disabled label { color: alpha(@lve_dim, 0.55); }
menu menuitem accelerator { color: @lve_dim; }
menu separator { background-color: #343b43; margin: 4px 0; min-height: 1px; }
menu menuitem check, menu menuitem radio { color: @lve_text; }
popover, popover.background { background-color: #22272d; border: 1px solid #0d0f12; border-radius: 10px; color: @lve_text; box-shadow: 0 6px 18px rgba(0,0,0,0.5); }
tooltip, tooltip.background { background-color: rgba(10, 12, 15, 0.96); color: @lve_text; border: 1px solid #3a424b; border-radius: 6px; text-shadow: none; }
tooltip * { color: @lve_text; }

/* Fields */
entry, spinbutton, spinbutton entry, textview, textview text, .lve-field {
  background-color: @lve_field; background-image: none; color: @lve_text; border-color: #39414a; box-shadow: none; border-radius: 6px; }
entry, spinbutton:not(.vertical) { min-height: 26px; border: 1px solid #39414a; }
spinbutton entry { border: none; background: transparent; }
entry:focus, spinbutton:focus-within, spinbutton:focus { border-color: @lve_accent; box-shadow: 0 0 0 2px alpha(@lve_accent, 0.25); }
entry:disabled, spinbutton:disabled { background-color: #20242a; color: alpha(@lve_dim, 0.6); }
entry placeholder, entry.search placeholder { color: alpha(@lve_dim, 0.8); }
spinbutton button { border: none; background: transparent; color: @lve_dim; box-shadow: none; min-width: 14px; padding: 0 3px; }
spinbutton button:hover { color: @lve_text; background-color: @lve_hover; }
textview text selection, entry selection { background-color: #2a8a3a; color: #fff; }

/* Buttons */
button { background-image: none; background-color: @lve_card; border: 1px solid #12151a; border-radius: 6px; color: @lve_text;
  box-shadow: none; text-shadow: none; -gtk-icon-shadow: none; padding: 3px 10px; min-height: 22px;
  transition: background-color 150ms ease-out, border-color 150ms ease-out, color 150ms ease-out; }
button:hover { background-color: @lve_hover; }
button:active, button:checked { background-color: #2f4a35; border-color: @lve_accent; color: #ffffff; }
button:disabled { background-color: #252a30; color: alpha(@lve_dim, 0.45); border-color: #1a1e23; }
button:disabled label { color: alpha(@lve_dim, 0.45); }
button.flat, .tbtn { background-color: transparent; border-color: transparent; }
button.flat:hover, .tbtn:hover { background-color: @lve_hover; }
.tbtn { padding: 4px 8px; border-radius: 6px; min-height: 22px; min-width: 18px; }
.tbtn.on, .tbtn:checked { background-color: #2f4a35; border-color: @lve_accent; }
.tbtn.ripple-on, .tbtn.ripple-on:checked { background-color: #3d5a28; border-color: #7be08f; color: #ffffff; }
.tbtn.ripple-on label { color: #ffffff; font-weight: bold; }
.tbtn:disabled { background-color: transparent; border-color: transparent; }
button.accent, button.suggested-action { background-color: @lve_accent; background-image: none; color: #ffffff; border: 1px solid #1f8a33;
  border-radius: 16px; padding: 5px 18px; font-weight: bold; box-shadow: 0 1px 2px rgba(0,0,0,0.35); }
button.accent:hover, button.suggested-action:hover { background-color: #36c24e; }
button.accent:disabled, button.suggested-action:disabled { background-color: #2a4a31; color: alpha(#ffffff, 0.55); border-color: #23402a; box-shadow: none; }
button.accent label, button.suggested-action label { color: #ffffff; }
button.big { padding: 9px 26px; border-radius: 20px; font-size: 11pt; }
button.destructive-action { background-color: #b5322a; color: #fff; border-color: #8a221c; }
button.ghost { background-color: alpha(#ffffff, 0.08); border: 1px solid alpha(#ffffff, 0.22); border-radius: 16px; padding: 5px 16px; font-weight: bold; }
button.ghost:hover { background-color: alpha(#ffffff, 0.16); }
button.link-like { background: transparent; border: none; color: #7be08f; padding: 0 2px; min-height: 0; }
button.link-like:hover { color: #a9f0b5; }
checkbutton, radiobutton { color: @lve_text; }
check, radio { background-image: none; background-color: @lve_field; border: 1px solid #4a535d; color: #ffffff; -gtk-icon-shadow: none; }
check:checked, radio:checked { background-color: @lve_accent; border-color: #1f8a33; }
switch { background-color: #3b434c; border: 1px solid #12151a; border-radius: 12px; }
switch:checked { background-color: @lve_accent; }
switch slider { background-color: #e7ebf0; border-radius: 10px; border: none; }

/* Segmented control */
.seg { background-color: @lve_field; border-radius: 8px; padding: 2px; border: 1px solid @lve_border; }
.seg button { background: transparent; border: none; border-radius: 6px; padding: 3px 12px; box-shadow: none; color: @lve_dim; font-weight: bold; min-height: 20px; }
.lve-media-bin .seg button { padding: 2px 3px; font-size: 9pt; }
.seg button:hover { color: @lve_text; background-color: alpha(#ffffff, 0.04); }
.seg button:checked { background-color: #3b434c; color: #ffffff; box-shadow: 0 1px 2px rgba(0,0,0,0.35); }
.seg button:checked label { color: #ffffff; }

/* Sliders */
scale trough { min-height: 4px; min-width: 4px; border-radius: 2px; background-color: #3b434c; border: none; }
scale highlight { background-image: none; background-color: @lve_accent; border-radius: 2px; border: none; }
scale slider { min-width: 14px; min-height: 14px; margin: -6px; border-radius: 7px; background-image: none; background-color: #f1f4f7; border: 1px solid #0d0f12; box-shadow: 0 1px 2px rgba(0,0,0,0.4); }
scale slider:hover { background-color: #ffffff; }
scale marks mark indicator { color: alpha(@lve_dim, 0.6); min-height: 4px; }
scale value { color: @lve_dim; font-feature-settings: "tnum"; }
scale.slim trough { min-height: 3px; }
scale.slim slider { min-width: 10px; min-height: 10px; margin: -4px; border-radius: 5px; }
progressbar trough { min-height: 10px; border-radius: 5px; background-color: #3b434c; border: none; }
progressbar progress { min-height: 10px; border-radius: 5px; background-image: none; background-color: @lve_accent; border: none; }
progressbar text { color: @lve_dim; }

/* Containers */
notebook, notebook > stack { background-color: transparent; }
notebook > header { background-color: transparent; border-color: @lve_border; }
notebook > header tab { color: @lve_dim; padding: 4px 12px; }
notebook > header tab:checked { color: @lve_text; box-shadow: inset 0 -2px @lve_accent; }
scrolledwindow, viewport, scrolledwindow viewport, flowbox, list, treeview.view { background-color: transparent; border: none; }
treeview.view { color: @lve_text; }
treeview.view:selected { background-color: #2a8a3a; }
treeview header button { background-color: @lve_panel; color: @lve_dim; border-color: @lve_border; }
list row { background-color: transparent; }
list row:hover { background-color: alpha(#ffffff, 0.04); }
frame > border { border-color: @lve_border; border-radius: 8px; }
separator { background-color: #343b43; min-width: 1px; min-height: 1px; }
paned > separator { background-color: @lve_border; min-width: 5px; min-height: 5px; background-image: none; }
paned > separator:hover { background-color: alpha(@lve_accent, 0.5); }
scrollbar { background-color: transparent; border: none; }
scrollbar slider { background-color: #4a535d; border-radius: 6px; min-width: 6px; min-height: 6px; border: 2px solid transparent; }
scrollbar slider:hover { background-color: #5c6670; }
combobox button, button.combo { background-color: @lve_field; border-color: #39414a; }
combobox arrow { color: @lve_dim; }
placessidebar, placessidebar list, .sidebar { background-color: @lve_panel; }
pathbar button { background-color: @lve_card; }
filechooser .dialog-action-box, dialog .dialog-action-area { background-color: transparent; }
dialog .dialog-action-area button { min-width: 80px; }
messagedialog .titlebar, messagedialog box { background-color: @lve_win; }
infobar { background-color: @lve_card; }
.app-notification { background-color: rgba(10,12,15,0.96); color: @lve_text; border-radius: 0 0 10px 10px; padding: 8px 14px; }

/* App areas */
.lve-toolbar { background-color: @lve_panel; border-bottom: 1px solid @lve_border; padding: 5px 10px; }
.compact-ui .lve-toolbar { padding: 2px 6px; }
.compact-ui .lve-status { padding: 0 8px; }
.lve-project-name { font-weight: bold; font-size: 10.5pt; color: @lve_text; }
.chip { background-color: @lve_field; border-radius: 9px; padding: 1px 9px; color: @lve_dim; font-size: 8.5pt; }
.chip-ok { background-color: #24402b; color: #7be08f; }
.chip-busy { background-color: #403a24; color: #f0d27a; }
.panel { background-color: @lve_panel; border: 1px solid @lve_border; border-radius: 10px; }
.card { background-color: @lve_card; border: 1px solid @lve_border; border-radius: 8px; }
.card-head { padding: 2px 0; }
.cap { color: @lve_dim; font-size: 8.5pt; font-weight: bold; }
.h1 { font-size: 11pt; font-weight: bold; }
.h2 { font-size: 10pt; font-weight: bold; }
.big-title { font-size: 15pt; font-weight: bold; color: #f1f4f7; }
.num { font-feature-settings: "tnum"; font-family: Monospace; }
.lve-timeline-bar { background-color: #14171b; padding: 4px 8px; border-top: 1px solid #000; border-bottom: 1px solid #000; }
.lve-timeline-bar .tbtn { color: #d8dde3; }
.lve-timeline-bar .tbtn:hover { background-color: #2a3038; }
.lve-timeline-bar .tbtn:checked { background-color: #1e3b24; border-color: @lve_accent_hi; }
.lve-timeline-bar .tlabel { color: #d8dde3; font-weight: bold; font-size: 9pt; }
.lve-status { background-color: @lve_panel; border-top: 1px solid @lve_border; padding: 2px 10px; color: @lve_dim; font-size: 8.5pt; }
.lve-status label { color: @lve_dim; }
.lve-track-headers { background-color: #15181c; }
.lve-track-header { background-color: #1d2227; border-radius: 6px; margin: 1px 4px 1px 4px; padding: 0 4px; }
.lve-track-header .track-name { font-weight: bold; font-size: 9pt; color: #e6e9ee; }
button.lve-track-button { background: alpha(white, 0.05); border: none; box-shadow: none; padding: 2px; min-width: 20px; min-height: 20px; border-radius: 5px; color: #9aa4ae; }
button.lve-track-button:hover { background-color: alpha(white, 0.08); color: #e6e9ee; }
button.lve-track-button:checked { background-color: alpha(#39ff14, 0.14); color: #39ff14; }
.lve-preview { background-color: #0e1013; }
.transport { background-color: #14171b; padding: 6px 12px; border-top: 1px solid #000; }
.transport label { color: #e7ebf0; }
.transport .tbtn { color: #d8dde3; }
.transport .seg { background-color: #23282e; border-color: #0b0d10; }
.transport .seg button { color: #aab3bd; padding: 2px 7px; }
.transport .seg button:checked { background-color: #3b434c; color: #fff; }
.tcode { font-family: Monospace; font-size: 14pt; font-weight: bold; color: #f1f4f7; }
.tcode-dim { font-family: Monospace; font-size: 9pt; color: #9aa4ae; }
button.playbtn { background-color: @lve_accent; background-image: none; border: 1px solid #1f8a33; border-radius: 22px; padding: 6px;
  min-width: 30px; min-height: 30px; box-shadow: 0 2px 6px rgba(0,0,0,0.45); color: #ffffff; }
button.playbtn:hover { background-color: #36c24e; }
.lve-inspector { background-color: @lve_panel; }
.lve-inspector .seg button { padding: 3px 5px; }
.lve-inspector .curve-ch button { padding: 2px 4px; }
.lve-inspector button.ghost { padding: 4px 8px; }
.lve-inspector spinbutton { padding: 0 2px; }
.lve-inspector spinbutton button { min-width: 12px; padding: 0 1px; }
.lve-inspector flowboxchild { padding: 0; background: transparent; }
.lve-inspector .preset-chip { padding: 4px 6px; }
.lve-media-bin { background-color: @lve_panel; }
.lve-panel { background-color: @lve_panel; border: 1px solid #2c3239; border-radius: 8px; margin: 4px; }
.lve-media-bin flowboxchild { padding: 0; background: transparent; }
.lve-media-bin .tile-name { font-size: 8.5pt; font-weight: 600; color: @lve_text; }
.lve-media-bin .tile-meta { font-size: 7.5pt; }
.empty-state .h2 { margin-top: 4px; }
.side-pad { padding: 8px; }
.tile { border-radius: 8px; padding: 2px; }
.tile label { color: @lve_text; }
.preset { background-color: @lve_card; border: 1px solid @lve_border; border-radius: 10px; padding: 8px 10px; }
.preset:hover { background-color: #313840; }
.preset.sel { border: 2px solid @lve_accent; background-color: #25322a; }
.preset label { color: @lve_text; }
.lve-export, .lve-recovery, .lve-overlay-card { background-color: @lve_win; }
.overlay-card { background-color: rgba(28, 32, 37, 0.97); border: 1px solid #3a424b; border-radius: 14px; padding: 16px 18px;
  box-shadow: 0 10px 30px rgba(0,0,0,0.6); }
.overlay-card label { color: @lve_text; }
.kbd { font-family: Monospace; font-size: 8.5pt; font-weight: bold; background-color: #343b43; color: #f1f4f7; border-radius: 4px; padding: 1px 6px; border-bottom: 2px solid #12151a; }
.cmd-row { padding: 6px 10px; border-radius: 6px; }
.cmd-row:selected { background-color: #2b5233; }
.cmd-row .cmd-path { color: @lve_dim; font-size: 8pt; }
.cmd-row:selected .cmd-path { color: #b9d8bf; }
entry placeholder, entry .placeholder { color: alpha(@lve_dim, 0.8); }
.swatch { min-width: 20px; min-height: 20px; padding: 0; border-radius: 10px; border: 2px solid alpha(#000, 0.5); }
.swatch:checked { border-color: #ffffff; }
.focus-mode .lve-toolbar { opacity: 0.6; }

/* Keyboard focus ring (review-1 B5). GTK only draws it after Tab or arrow
   navigation, never for mouse clicks. */
*:focus { outline-color: alpha(@lve_accent_hi, 0.85); outline-style: solid; outline-width: 2px; outline-offset: -2px; }
button:focus, .tbtn:focus, checkbutton:focus check, radiobutton:focus radio, switch:focus, scale:focus slider { outline-offset: 1px; }
entry:focus, spinbutton:focus-within, textview:focus { outline-width: 0; }
)CSS";

}  // namespace

Rgb audio_color(int index) {
    static const Rgb list[] = {kVoice, kMusic, {0.20, 0.55, 0.66}, {0.70, 0.48, 0.24}};
    return list[std::abs(index) % 4];
}

void apply() {
    // Process-local settings beat XSETTINGS, so only this app turns dark.
    // Adwaita is built into GTK, so this works whatever theme LCOS uses;
    // file choosers, menus and tooltips follow it.
    auto settings = Gtk::Settings::get_default();
    if (settings) {
        settings->property_gtk_theme_name() = "Adwaita";
        settings->property_gtk_application_prefer_dark_theme() = true;
    }
    auto css = Gtk::CssProvider::create();
    try {
        css->load_from_data(kCss);
        Gtk::StyleContext::add_provider_for_screen(Gdk::Screen::get_default(), css,
                                                   GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    } catch (const Glib::Error &e) {
        g_warning("theme: %s", e.what().c_str());
    }
}

bool animations() {
    auto settings = Gtk::Settings::get_default();
    return !settings || settings->property_gtk_enable_animations().get_value();
}

void rounded_rect(const Cairo::RefPtr<Cairo::Context> &cr, double x, double y, double w, double h, double r) {
    r = std::max(0.0, std::min({r, w / 2, h / 2}));
    cr->begin_new_sub_path();
    cr->arc(x + w - r, y + r, r, -M_PI / 2, 0);
    cr->arc(x + w - r, y + h - r, r, 0, M_PI / 2);
    cr->arc(x + r, y + h - r, r, M_PI / 2, M_PI);
    cr->arc(x + r, y + r, r, M_PI, 3 * M_PI / 2);
    cr->close_path();
}

double text(const Cairo::RefPtr<Cairo::Context> &cr, Gtk::Widget &w, double x, double y, const std::string &s,
            double size, bool bold, double r, double g, double b, double a, char anchor, double max_width, bool mono) {
    auto layout = w.create_pango_layout(s);
    Pango::FontDescription fd;
    fd.set_family(mono ? "Monospace" : "Sans");
    fd.set_size(int(size * PANGO_SCALE));
    fd.set_weight(bold ? Pango::WEIGHT_BOLD : Pango::WEIGHT_NORMAL);
    layout->set_font_description(fd);
    if (max_width > 0) {
        layout->set_width(int(max_width * PANGO_SCALE));
        layout->set_ellipsize(Pango::ELLIPSIZE_END);
    }
    int tw = 0, th = 0;
    layout->get_pixel_size(tw, th);
    const double ox = anchor == 'c' ? x - tw / 2.0 : anchor == 'r' ? x - tw : x;
    cr->set_source_rgba(r, g, b, a);
    cr->move_to(std::round(ox), std::round(y - th / 2.0));
    layout->show_in_cairo_context(cr);
    return tw;
}

void pill(const Cairo::RefPtr<Cairo::Context> &cr, Gtk::Widget &w, double x, double y, const std::string &s, Rgb fg,
          double size, bool bold) {
    auto layout = w.create_pango_layout(s);
    Pango::FontDescription fd;
    fd.set_family("Sans");
    fd.set_size(int(size * PANGO_SCALE));
    fd.set_weight(bold ? Pango::WEIGHT_BOLD : Pango::WEIGHT_NORMAL);
    layout->set_font_description(fd);
    int tw = 0, th = 0;
    layout->get_pixel_size(tw, th);
    const double ph = th + 6;
    rounded_rect(cr, x, y, tw + 18, ph, ph / 2);
    cr->set_source_rgba(0.04, 0.05, 0.06, 0.92);
    cr->fill();
    cr->set_source_rgb(fg.r, fg.g, fg.b);
    cr->move_to(x + 9, y + 3);
    layout->show_in_cairo_context(cr);
}

void draw_mark(const Cairo::RefPtr<Cairo::Context> &cr, double x, double y, double s) {
    cr->save();
    rounded_rect(cr, x, y, s, s, s * 0.24);
    auto g = Cairo::LinearGradient::create(x, y, x, y + s);
    g->add_color_stop_rgb(0, 0.20, 0.76, 0.30);
    g->add_color_stop_rgb(1, 0.11, 0.50, 0.19);
    cr->set_source(g);
    cr->fill();
    // "LV": an L stroke and a play triangle.
    cr->set_source_rgb(1, 1, 1);
    cr->set_line_width(s * 0.09);
    cr->set_line_cap(Cairo::LINE_CAP_ROUND);
    cr->set_line_join(Cairo::LINE_JOIN_ROUND);
    cr->move_to(x + s * 0.26, y + s * 0.24);
    cr->line_to(x + s * 0.26, y + s * 0.76);
    cr->line_to(x + s * 0.48, y + s * 0.76);
    cr->stroke();
    cr->move_to(x + s * 0.50, y + s * 0.26);
    cr->line_to(x + s * 0.80, y + s * 0.50);
    cr->line_to(x + s * 0.50, y + s * 0.62);
    cr->close_path();
    cr->fill();
    cr->restore();
}

}  // namespace theme
