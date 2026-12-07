//! Keyboard-anchored colour + hardware lighting popover matching compact studio UI.
#![forbid(unsafe_code)]
use crate::{client, lighting};
use gtk::{cairo, prelude::*};
use std::{cell::Cell, rc::Rc};

const BRIGHTNESS_LEVELS: [(&str, f64, &str); 5] = [
    ("Off", 0.0, "Off (0%)"),
    ("1", 25.0, "Level 1 (25%)"),
    ("2", 50.0, "Level 2 (50%)"),
    ("3", 75.0, "Level 3 (75%)"),
    ("4", 100.0, "Level 4 (100%)"),
];

const SPEED_LEVELS: [(u32, &str); 5] = [
    (1, "Slowest (1)"),
    (2, "Slow (2)"),
    (3, "Medium (3)"),
    (4, "Fast (4)"),
    (5, "Fastest (5)"),
];

/// Saturated firmware-safe colours accepted across WMI Method 20 RGB effects.
const EFFECT_PALETTE: [(&str, &str); 12] = [
    ("Red", "ff0000"),
    ("Orange", "ff6600"),
    ("Amber", "ffaa00"),
    ("Yellow", "ffff00"),
    ("Lime", "80ff00"),
    ("Green", "00ff00"),
    ("Cyan", "00ffff"),
    ("Sky", "0088ff"),
    ("Blue", "0000ff"),
    ("Purple", "8000ff"),
    ("Magenta", "ff00ff"),
    ("White", "ffffff"),
];

pub fn snap_brightness(pct: f64) -> f64 {
    let pct = pct.clamp(0.0, 100.0);
    if pct < 12.5 {
        0.0
    } else if pct < 37.5 {
        25.0
    } else if pct < 62.5 {
        50.0
    } else if pct < 87.5 {
        75.0
    } else {
        100.0
    }
}

pub fn brightness_label(pct: f64) -> &'static str {
    match snap_brightness(pct) as u32 {
        0 => "Off",
        25 => "L1",
        50 => "L2",
        75 => "L3",
        _ => "L4",
    }
}

pub fn snap_effect_color(rgb: [f64; 3]) -> [f64; 3] {
    let mut best = [1.0, 0.0, 0.0];
    let mut best_dist = f64::INFINITY;
    for (_, hex) in EFFECT_PALETTE {
        if let Some(cand) = lighting::parse_color(hex) {
            let d = (rgb[0] - cand[0]).powi(2)
                + (rgb[1] - cand[1]).powi(2)
                + (rgb[2] - cand[2]).powi(2);
            if d < best_dist {
                best_dist = d;
                best = cand;
            }
        }
    }
    best
}

pub fn hsv_to_rgb(h: f64, s: f64, v: f64) -> [f64; 3] {
    let h = h.rem_euclid(360.0);
    let s = s.clamp(0.0, 1.0);
    let v = v.clamp(0.0, 1.0);
    let c = v * s;
    let x = c * (1.0 - ((h / 60.0).rem_euclid(2.0) - 1.0).abs());
    let m = v - c;
    let (r, g, b) = match (h / 60.0) as u32 {
        0 => (c, x, 0.0),
        1 => (x, c, 0.0),
        2 => (0.0, c, x),
        3 => (0.0, x, c),
        4 => (x, 0.0, c),
        _ => (c, 0.0, x),
    };
    [r + m, g + m, b + m]
}

pub fn rgb_to_hsv(rgb: [f64; 3]) -> (f64, f64, f64) {
    let [r, g, b] = rgb.map(|c| c.clamp(0.0, 1.0));
    let max = r.max(g).max(b);
    let min = r.min(g).min(b);
    let delta = max - min;
    let h = if delta < 1e-6 {
        0.0
    } else if (max - r).abs() < 1e-6 {
        60.0 * (((g - b) / delta).rem_euclid(6.0))
    } else if (max - g).abs() < 1e-6 {
        60.0 * ((b - r) / delta + 2.0)
    } else {
        60.0 * ((r - g) / delta + 4.0)
    };
    let s = if max < 1e-6 { 0.0 } else { delta / max };
    (h, s, max)
}

type ColorCallback = Rc<dyn Fn([f64; 3])>;

pub struct PopoverTarget<'a> {
    pub x: i32,
    pub y: i32,
    pub area_height: i32,
    pub heading: &'a str,
    pub rgb: [f64; 3],
    pub brightness: f64,
    pub speed: f64,
    pub direction: u32,
    pub allow_color: bool,
    pub effect_palette: bool,
    pub show_speed: bool,
    pub show_direction: bool,
}

fn swatch_dot(rgb: [f64; 3], size: i32) -> gtk::DrawingArea {
    let dot = gtk::DrawingArea::builder()
        .content_width(size)
        .content_height(size)
        .build();
    dot.set_draw_func(move |_, ctx, w, h| {
        let r = (w.min(h) as f64) / 2.0;
        ctx.arc(
            w as f64 / 2.0,
            h as f64 / 2.0,
            r,
            0.0,
            std::f64::consts::TAU,
        );
        ctx.set_source_rgb(rgb[0], rgb[1], rgb[2]);
        let _ = ctx.fill();
    });
    dot
}

fn highlight_active<T: PartialEq + Copy>(buttons: &[(gtk::Button, T)], active: T) {
    for (btn, val) in buttons {
        if *val == active {
            btn.add_css_class("mode-active");
        } else {
            btn.remove_css_class("mode-active");
        }
    }
}

#[derive(Clone)]
pub struct KeyboardPopover {
    pub popover: gtk::Popover,
    title: gtk::Label,
    custom_color_box: gtk::Box,
    effect_palette_box: gtk::Box,
    effect_swatches: Vec<(gtk::Button, [f64; 3])>,
    sv_area: gtk::DrawingArea,
    hue_area: gtk::DrawingArea,
    hex_entry: gtk::Entry,
    brightness_buttons: Vec<(gtk::Button, f64)>,
    effect_row: gtk::Box,
    speed_row: gtk::Box,
    speed_buttons: Vec<(gtk::Button, u32)>,
    direction_row: gtk::Box,
    direction: gtk::DropDown,
    hsv: Rc<Cell<(f64, f64, f64)>>,
    syncing: Rc<Cell<bool>>,
}

impl KeyboardPopover {
    pub fn new(
        parent: &impl IsA<gtk::Widget>,
        on_color: impl Fn([f64; 3]) + 'static,
        on_brightness: impl Fn(f64) + 'static,
        on_speed: impl Fn(f64) + 'static,
        on_direction: impl Fn(u32) + 'static,
        on_apply: impl Fn() + 'static,
    ) -> Self {
        let popover = gtk::Popover::new();
        popover.set_parent(parent);
        popover.set_autohide(true);
        popover.add_css_class("picker-popover");

        let root = gtk::Box::new(gtk::Orientation::Vertical, 8);
        root.set_margin_top(8);
        root.set_margin_bottom(8);
        root.set_margin_start(8);
        root.set_margin_end(8);
        root.set_width_request(246);

        let title = gtk::Label::new(Some("Zone 1"));
        title.set_xalign(0.0);
        title.add_css_class("section-title");
        root.append(&title);

        let hsv = Rc::new(Cell::new((172.0_f64, 0.70_f64, 0.87_f64)));
        let syncing = Rc::new(Cell::new(false));
        let on_color: ColorCallback = Rc::new(on_color);

        // Full 24-bit HSV picker + HEX entry (for Four-zone colours)
        let custom_color_box = gtk::Box::new(gtk::Orientation::Vertical, 7);
        let sv_area = gtk::DrawingArea::builder()
            .content_width(232)
            .content_height(104)
            .build();
        let hue_area = gtk::DrawingArea::builder()
            .content_width(232)
            .content_height(14)
            .build();

        let sv_hsv = hsv.clone();
        sv_area.set_draw_func(move |_, ctx, w, h| {
            let (hue, sat, val) = sv_hsv.get();
            let w = w as f64;
            let h = h as f64;
            let pure = hsv_to_rgb(hue, 1.0, 1.0);
            let r = 8.0;

            ctx.new_sub_path();
            ctx.arc(w - r, r, r, -std::f64::consts::FRAC_PI_2, 0.0);
            ctx.arc(w - r, h - r, r, 0.0, std::f64::consts::FRAC_PI_2);
            ctx.arc(
                r,
                h - r,
                r,
                std::f64::consts::FRAC_PI_2,
                std::f64::consts::PI,
            );
            ctx.arc(
                r,
                r,
                r,
                std::f64::consts::PI,
                3.0 * std::f64::consts::FRAC_PI_2,
            );
            ctx.close_path();
            ctx.clip();

            let horiz = cairo::LinearGradient::new(0.0, 0.0, w, 0.0);
            horiz.add_color_stop_rgb(0.0, 1.0, 1.0, 1.0);
            horiz.add_color_stop_rgb(1.0, pure[0], pure[1], pure[2]);
            let _ = ctx.set_source(&horiz);
            let _ = ctx.paint();

            let vert = cairo::LinearGradient::new(0.0, 0.0, 0.0, h);
            vert.add_color_stop_rgba(0.0, 0.0, 0.0, 0.0, 0.0);
            vert.add_color_stop_rgba(1.0, 0.0, 0.0, 0.0, 1.0);
            let _ = ctx.set_source(&vert);
            let _ = ctx.paint();

            let cx = (sat * w).clamp(6.0, (w - 6.0).max(6.0));
            let cy = ((1.0 - val) * h).clamp(6.0, (h - 6.0).max(6.0));
            ctx.arc(cx, cy, 5.5, 0.0, std::f64::consts::TAU);
            ctx.set_source_rgba(0.0, 0.0, 0.0, 0.55);
            ctx.set_line_width(3.0);
            let _ = ctx.stroke_preserve();
            ctx.set_source_rgb(1.0, 1.0, 1.0);
            ctx.set_line_width(1.75);
            let _ = ctx.stroke();
        });

        let hue_hsv = hsv.clone();
        hue_area.set_draw_func(move |_, ctx, w, h| {
            let (hue, _, _) = hue_hsv.get();
            let w = w as f64;
            let hh = h as f64;
            let r = hh / 2.0;

            ctx.new_sub_path();
            ctx.arc(
                w - r,
                r,
                r,
                -std::f64::consts::FRAC_PI_2,
                std::f64::consts::FRAC_PI_2,
            );
            ctx.arc(
                r,
                r,
                r,
                std::f64::consts::FRAC_PI_2,
                3.0 * std::f64::consts::FRAC_PI_2,
            );
            ctx.close_path();
            ctx.clip();

            let grad = cairo::LinearGradient::new(0.0, 0.0, w, 0.0);
            for (stop, [cr, cg, cb]) in [
                (0.0, [1.0, 0.0, 0.0]),
                (1.0 / 6.0, [1.0, 1.0, 0.0]),
                (2.0 / 6.0, [0.0, 1.0, 0.0]),
                (3.0 / 6.0, [0.0, 1.0, 1.0]),
                (4.0 / 6.0, [0.0, 0.0, 1.0]),
                (5.0 / 6.0, [1.0, 0.0, 1.0]),
                (1.0, [1.0, 0.0, 0.0]),
            ] {
                grad.add_color_stop_rgb(stop, cr, cg, cb);
            }
            let _ = ctx.set_source(&grad);
            let _ = ctx.paint();

            let cx = (hue.rem_euclid(360.0) / 360.0 * w).clamp(r, (w - r).max(r));
            ctx.arc(cx, hh / 2.0, r - 1.5, 0.0, std::f64::consts::TAU);
            ctx.set_source_rgba(0.0, 0.0, 0.0, 0.55);
            ctx.set_line_width(3.0);
            let _ = ctx.stroke_preserve();
            ctx.set_source_rgb(1.0, 1.0, 1.0);
            ctx.set_line_width(1.75);
            let _ = ctx.stroke();
        });

        let hex_row = gtk::Box::new(gtk::Orientation::Horizontal, 8);
        let hex_tag = gtk::Label::new(Some("HEX"));
        hex_tag.add_css_class("muted");
        let hex_entry = gtk::Entry::builder()
            .text("44DDCC")
            .max_length(7)
            .width_chars(8)
            .build();
        hex_row.append(&hex_tag);
        hex_row.append(&hex_entry);

        let emit_from_hsv = {
            let hsv = hsv.clone();
            let syncing = syncing.clone();
            let sv_weak = sv_area.downgrade();
            let hue_weak = hue_area.downgrade();
            let hex_weak = hex_entry.downgrade();
            let cb = on_color.clone();
            move || {
                let (h, s, v) = hsv.get();
                let rgb = hsv_to_rgb(h, s, v);
                if let Some(sv) = sv_weak.upgrade() {
                    sv.queue_draw();
                }
                if let Some(hue) = hue_weak.upgrade() {
                    hue.queue_draw();
                }
                if let Some(entry) = hex_weak.upgrade() {
                    syncing.set(true);
                    entry.set_text(&lighting::hex(rgb).to_uppercase());
                    entry.remove_css_class("error");
                    syncing.set(false);
                }
                cb(rgb);
            }
        };

        let sv_drag = gtk::GestureDrag::new();
        let sv_origin = Rc::new(Cell::new((0.0_f64, 0.0_f64)));
        let sv_o1 = sv_origin.clone();
        let sv_hsv1 = hsv.clone();
        let sv_w1 = sv_area.downgrade();
        let emit1 = emit_from_hsv.clone();
        sv_drag.connect_drag_begin(move |_, x, y| {
            sv_o1.set((x, y));
            if let Some(area) = sv_w1.upgrade() {
                let (h, _, _) = sv_hsv1.get();
                let s = (x / area.width().max(1) as f64).clamp(0.0, 1.0);
                let v = (1.0 - y / area.height().max(1) as f64).clamp(0.0, 1.0);
                sv_hsv1.set((h, s, v));
                emit1();
            }
        });
        let sv_o2 = sv_origin;
        let sv_hsv2 = hsv.clone();
        let sv_w2 = sv_area.downgrade();
        let emit2 = emit_from_hsv.clone();
        sv_drag.connect_drag_update(move |_, dx, dy| {
            if let Some(area) = sv_w2.upgrade() {
                let (ox, oy) = sv_o2.get();
                let (h, _, _) = sv_hsv2.get();
                let s = ((ox + dx) / area.width().max(1) as f64).clamp(0.0, 1.0);
                let v = (1.0 - (oy + dy) / area.height().max(1) as f64).clamp(0.0, 1.0);
                sv_hsv2.set((h, s, v));
                emit2();
            }
        });
        sv_area.add_controller(sv_drag);

        let hue_drag = gtk::GestureDrag::new();
        let hue_origin = Rc::new(Cell::new(0.0_f64));
        let ho1 = hue_origin.clone();
        let hh1 = hsv.clone();
        let hw1 = hue_area.downgrade();
        let emit3 = emit_from_hsv.clone();
        hue_drag.connect_drag_begin(move |_, x, _| {
            ho1.set(x);
            if let Some(area) = hw1.upgrade() {
                let (_, s, v) = hh1.get();
                let h = (x / area.width().max(1) as f64).clamp(0.0, 1.0) * 359.9;
                hh1.set((h, s, v));
                emit3();
            }
        });
        let ho2 = hue_origin;
        let hh2 = hsv.clone();
        let hw2 = hue_area.downgrade();
        let emit4 = emit_from_hsv.clone();
        hue_drag.connect_drag_update(move |_, dx, _| {
            if let Some(area) = hw2.upgrade() {
                let (_, s, v) = hh2.get();
                let h = ((ho2.get() + dx) / area.width().max(1) as f64).clamp(0.0, 1.0) * 359.9;
                hh2.set((h, s, v));
                emit4();
            }
        });
        hue_area.add_controller(hue_drag);

        let hex_sync = syncing.clone();
        let hex_hsv = hsv.clone();
        let hex_sv_w = sv_area.downgrade();
        let hex_hue_w = hue_area.downgrade();
        let hex_cb = on_color.clone();
        hex_entry.connect_changed(move |entry| {
            if hex_sync.get() {
                return;
            }
            if let Some(rgb) = lighting::parse_color(&entry.text()) {
                entry.remove_css_class("error");
                hex_hsv.set(rgb_to_hsv(rgb));
                if let Some(sv) = hex_sv_w.upgrade() {
                    sv.queue_draw();
                }
                if let Some(hue) = hex_hue_w.upgrade() {
                    hue.queue_draw();
                }
                hex_cb(rgb);
            } else {
                entry.add_css_class("error");
            }
        });

        let swatches = gtk::Box::new(gtk::Orientation::Horizontal, 5);
        for value in [
            "ff4055", "ff9f43", "ffe66d", "53e58c", "43d9e8", "6366f1", "bd8cff", "ff88cc",
        ] {
            let btn = gtk::Button::new();
            btn.add_css_class("swatch");
            btn.set_tooltip_text(Some(&format!("#{value}")));
            let rgb = lighting::parse_color(value).unwrap();
            btn.set_child(Some(&swatch_dot(rgb, 20)));
            let shsv = hsv.clone();
            let semit = emit_from_hsv.clone();
            btn.connect_clicked(move |_| {
                shsv.set(rgb_to_hsv(rgb));
                semit();
            });
            swatches.append(&btn);
        }

        custom_color_box.append(&sv_area);
        custom_color_box.append(&hue_area);
        custom_color_box.append(&hex_row);
        custom_color_box.append(&swatches);
        root.append(&custom_color_box);

        // Hardware effect colour palette (discrete firmware-safe colours for RGB effects)
        let effect_palette_box = gtk::Box::new(gtk::Orientation::Vertical, 6);
        let pal_lbl = gtk::Label::new(Some("Effect colour"));
        pal_lbl.add_css_class("muted");
        pal_lbl.set_xalign(0.0);
        effect_palette_box.append(&pal_lbl);
        let pal_grid = gtk::Grid::builder()
            .column_spacing(7)
            .row_spacing(7)
            .build();
        let mut effect_swatches = Vec::new();
        for (idx, (name, hex)) in EFFECT_PALETTE.iter().enumerate() {
            let btn = gtk::Button::new();
            btn.add_css_class("swatch");
            btn.set_tooltip_text(Some(&format!("{name} (#{})", hex.to_uppercase())));
            let rgb = lighting::parse_color(hex).unwrap();
            btn.set_child(Some(&swatch_dot(rgb, 22)));
            pal_grid.attach(&btn, (idx % 6) as i32, (idx / 6) as i32, 1, 1);
            effect_swatches.push((btn, rgb));
        }
        let palette_group = Rc::new(effect_swatches.clone());
        for (btn, rgb) in &effect_swatches {
            let group = palette_group.clone();
            let cb = on_color.clone();
            let rgb = *rgb;
            btn.connect_clicked(move |_| {
                highlight_active(&group, rgb);
                cb(rgb);
            });
        }
        effect_palette_box.append(&pal_grid);
        root.append(&effect_palette_box);

        // Brightness: Off + 4 hardware levels
        let bright_col = gtk::Box::new(gtk::Orientation::Vertical, 4);
        let b_lbl = gtk::Label::new(Some("Brightness"));
        b_lbl.add_css_class("muted");
        b_lbl.set_xalign(0.0);
        bright_col.append(&b_lbl);
        let bright_row = gtk::Box::new(gtk::Orientation::Horizontal, 5);
        let mut brightness_buttons = Vec::new();
        for (label, value, tip) in BRIGHTNESS_LEVELS {
            let btn = gtk::Button::with_label(label);
            btn.add_css_class("seg");
            btn.set_tooltip_text(Some(tip));
            bright_row.append(&btn);
            brightness_buttons.push((btn, value));
        }
        let b_group = Rc::new(brightness_buttons.clone());
        let on_brightness = Rc::new(on_brightness);
        for (btn, val) in &brightness_buttons {
            let group = b_group.clone();
            let cb = on_brightness.clone();
            let sync = syncing.clone();
            let val = *val;
            btn.connect_clicked(move |_| {
                highlight_active(&group, val);
                if !sync.get() {
                    cb(val);
                }
            });
        }
        bright_col.append(&bright_row);
        root.append(&bright_col);

        // Speed (1-5) & direction row
        let effect_row = gtk::Box::new(gtk::Orientation::Vertical, 6);
        let speed_row = gtk::Box::new(gtk::Orientation::Vertical, 4);
        let s_lbl = gtk::Label::new(Some("Speed"));
        s_lbl.add_css_class("muted");
        s_lbl.set_xalign(0.0);
        speed_row.append(&s_lbl);
        let speed_pills = gtk::Box::new(gtk::Orientation::Horizontal, 5);
        let mut speed_buttons = Vec::new();
        for (level, tip) in SPEED_LEVELS {
            let btn = gtk::Button::with_label(&level.to_string());
            btn.add_css_class("seg");
            btn.set_tooltip_text(Some(tip));
            speed_pills.append(&btn);
            speed_buttons.push((btn, level));
        }
        let s_group = Rc::new(speed_buttons.clone());
        let on_speed = Rc::new(on_speed);
        for (btn, level) in &speed_buttons {
            let group = s_group.clone();
            let cb = on_speed.clone();
            let sync = syncing.clone();
            let level = *level;
            btn.connect_clicked(move |_| {
                highlight_active(&group, level);
                if !sync.get() {
                    cb(level as f64);
                }
            });
        }
        speed_row.append(&speed_pills);
        effect_row.append(&speed_row);

        let direction_row = gtk::Box::new(gtk::Orientation::Horizontal, 8);
        let d_lbl = gtk::Label::new(Some("Direction"));
        d_lbl.add_css_class("muted");
        d_lbl.set_hexpand(true);
        d_lbl.set_xalign(0.0);
        let direction = gtk::DropDown::from_strings(&["L → R", "R → L"]);
        direction_row.append(&d_lbl);
        direction_row.append(&direction);
        effect_row.append(&direction_row);
        root.append(&effect_row);

        let d_sync = syncing.clone();
        direction.connect_selected_notify(move |drop| {
            if !d_sync.get() {
                on_direction(drop.selected());
            }
        });

        let footer = gtk::Box::new(gtk::Orientation::Horizontal, 8);
        footer.set_halign(gtk::Align::End);
        let apply = client::compact_button("Apply", "object-select-symbolic");
        apply.add_css_class("suggested-action");
        let pop_weak = popover.downgrade();
        apply.connect_clicked(move |_| {
            on_apply();
            if let Some(pop) = pop_weak.upgrade() {
                pop.popdown();
            }
        });
        footer.append(&apply);
        root.append(&footer);

        popover.set_child(Some(&root));

        Self {
            popover,
            title,
            custom_color_box,
            effect_palette_box,
            effect_swatches,
            sv_area,
            hue_area,
            hex_entry,
            brightness_buttons,
            effect_row,
            speed_row,
            speed_buttons,
            direction_row,
            direction,
            hsv,
            syncing,
        }
    }

    pub fn open_at(&self, target: PopoverTarget<'_>) {
        self.syncing.set(true);
        self.title.set_text(target.heading);

        self.custom_color_box
            .set_visible(target.allow_color && !target.effect_palette);
        self.effect_palette_box
            .set_visible(target.allow_color && target.effect_palette);

        if target.effect_palette {
            highlight_active(&self.effect_swatches, snap_effect_color(target.rgb));
        } else {
            self.hsv.set(rgb_to_hsv(target.rgb));
            self.hex_entry
                .set_text(&lighting::hex(target.rgb).to_uppercase());
            self.hex_entry.remove_css_class("error");
            self.sv_area.queue_draw();
            self.hue_area.queue_draw();
        }

        highlight_active(&self.brightness_buttons, snap_brightness(target.brightness));

        self.effect_row
            .set_visible(target.show_speed || target.show_direction);
        self.speed_row.set_visible(target.show_speed);
        highlight_active(
            &self.speed_buttons,
            (target.speed.round() as u32).clamp(1, 5),
        );
        self.direction_row.set_visible(target.show_direction);
        self.direction.set_selected(target.direction.min(1));
        self.syncing.set(false);

        self.popover
            .set_position(if target.y >= target.area_height / 3 {
                gtk::PositionType::Top
            } else {
                gtk::PositionType::Bottom
            });
        let rect = gtk::gdk::Rectangle::new(target.x, target.y, 1, 1);
        self.popover.set_pointing_to(Some(&rect));
        self.popover.popup();
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn hsv_round_trip() {
        for rgb in [
            [1.0, 0.0, 0.0],
            [0.27, 0.87, 0.8],
            [0.39, 0.40, 0.95],
            [0.0, 0.0, 0.0],
        ] {
            let (h, s, v) = rgb_to_hsv(rgb);
            let out = hsv_to_rgb(h, s, v);
            for i in 0..3 {
                assert!((rgb[i] - out[i]).abs() < 1e-4, "{rgb:?} -> {out:?}");
            }
        }
    }

    #[test]
    fn snaps_hardware_brightness_and_effect_colors() {
        assert_eq!(snap_brightness(95.0), 100.0);
        assert_eq!(snap_brightness(72.0), 75.0);
        assert_eq!(snap_brightness(5.0), 0.0);
        assert_eq!(brightness_label(50.0), "L2");
        assert_eq!(snap_effect_color([0.9, 0.05, 0.05]), [1.0, 0.0, 0.0]);
    }
}
