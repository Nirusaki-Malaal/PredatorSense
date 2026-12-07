//! Four-zone lighting editor with interactive keyboard-anchored colour and effect popover.
use crate::{
    client::{self, Client},
    color_picker::{brightness_label, snap_brightness, KeyboardPopover, PopoverTarget},
    keyboard_preview,
    lighting::{self, Lighting},
};
use gtk::prelude::*;
use predator_core::Status;
use std::{
    cell::{OnceCell, RefCell},
    rc::Rc,
};

#[derive(Clone, PartialEq)]
struct LightingSnapshot {
    effect: Option<String>,
    zones: Option<String>,
    per_zone: bool,
}

#[derive(Clone)]
pub struct Keyboard {
    pub widget: gtk::Box,
    kind: gtk::DropDown,
    mode: gtk::DropDown,
    state: Rc<RefCell<Lighting>>,
    preview: gtk::DrawingArea,
    summary: gtk::Label,
    apply: gtk::Button,
    previous: RefCell<Option<LightingSnapshot>>,
}

fn note(text: &str) -> gtk::Label {
    let label = gtk::Label::new(Some(text));
    label.set_xalign(0.0);
    label.set_wrap(true);
    label.add_css_class("muted");
    label
}

fn format_summary(state: &Lighting) -> String {
    let bright = brightness_label(state.brightness * 100.0);
    if state.zones {
        format!(
            "Four-zone · {bright} · #{} #{} #{} #{}",
            lighting::hex(state.colors[0]).to_uppercase(),
            lighting::hex(state.colors[1]).to_uppercase(),
            lighting::hex(state.colors[2]).to_uppercase(),
            lighting::hex(state.colors[3]).to_uppercase(),
        )
    } else {
        let effect = lighting::EFFECTS[state.effect as usize];
        let speed = if state.effect >= 2 {
            format!(" · S{}", (state.speed.round() as u32).clamp(1, 5))
        } else {
            String::new()
        };
        let color = if matches!(state.effect, 2 | 3) {
            String::from(" · Firmware spectrum")
        } else {
            format!(" · #{}", lighting::hex(state.colors[0]).to_uppercase())
        };
        format!("{effect}{speed} · {bright}{color}")
    }
}

fn apply_state(client: &Client, state: &Lighting) {
    let brightness = snap_brightness(state.brightness * 100.0) as u32;
    let (feature, value) = if state.zones {
        (
            "per_zone_mode",
            format!(
                "{},{},{},{},{}",
                lighting::hex(state.colors[0]),
                lighting::hex(state.colors[1]),
                lighting::hex(state.colors[2]),
                lighting::hex(state.colors[3]),
                brightness
            ),
        )
    } else {
        let effect = state.effect;
        let direction = if matches!(effect, 3 | 4) {
            u32::from(state.reverse) + 1
        } else {
            0
        };
        let speed = if effect >= 2 {
            (state.speed.round() as u32).clamp(1, 5)
        } else {
            0
        };
        let rgb = if matches!(effect, 2 | 3) {
            [0.0, 0.0, 0.0]
        } else {
            state.colors[0]
        };
        (
            "four_zone_mode",
            format!(
                "{effect},{speed},{brightness},{direction},{},{},{}",
                lighting::channel(rgb[0]),
                lighting::channel(rgb[1]),
                lighting::channel(rgb[2])
            ),
        )
    };
    if let Err(error) = predator_core::validate(feature, &value) {
        client.error(&error);
        return;
    }
    client.set(feature, value);
}

impl Keyboard {
    pub fn new(client: &Client) -> Self {
        let widget = client::page(
            "Keyboard lighting",
            "Click any key on the keyboard to edit colour, brightness, or effect speed",
        );
        let state = Rc::new(RefCell::new(Lighting::default()));
        let kind = gtk::DropDown::from_strings(&["RGB effects", "Four-zone colours"]);
        let mode = gtk::DropDown::from_strings(&lighting::EFFECTS);
        let apply = client::compact_button("Apply", "object-select-symbolic");
        apply.add_css_class("suggested-action");

        let toolbar = gtk::Box::new(gtk::Orientation::Horizontal, 12);
        let kind_column = gtk::Box::new(gtk::Orientation::Vertical, 6);
        kind_column.append(&note("LIGHTING TYPE"));
        kind_column.append(&kind);
        let mode_column = gtk::Box::new(gtk::Orientation::Vertical, 6);
        mode_column.append(&note("RGB MODE"));
        mode_column.append(&mode);
        let spacer = gtk::Box::new(gtk::Orientation::Horizontal, 0);
        spacer.set_hexpand(true);
        apply.set_valign(gtk::Align::End);
        toolbar.append(&kind_column);
        toolbar.append(&mode_column);
        toolbar.append(&spacer);
        toolbar.append(&apply);
        widget.append(&toolbar);

        let hero = client::card(
            "Interactive keyboard",
            "Click a key to pick colours, brightness, speed, and direction",
        );
        let summary = note(&format_summary(&state.borrow()));
        summary.set_hexpand(true);

        let popover_slot: Rc<OnceCell<KeyboardPopover>> = Rc::new(OnceCell::new());
        let popover_click = popover_slot.clone();
        let state_click = state.clone();
        let preview =
            keyboard_preview::new(state.clone(), move |zone, x, y, area_width, area_height| {
                let Some(popover) = popover_click.get() else {
                    return;
                };
                let current = *state_click.borrow();
                let heading = if current.zones {
                    format!("Zone {zone}")
                } else {
                    lighting::EFFECTS[current.effect as usize].to_string()
                };
                let rgb = if current.zones {
                    current.colors[zone - 1]
                } else {
                    current.colors[0]
                };
                let allow_color = current.zones || !matches!(current.effect, 2 | 3);
                let show_speed = !current.zones && current.effect >= 2;
                let show_direction = !current.zones && matches!(current.effect, 3 | 4);
                popover.open_at(PopoverTarget {
                    x,
                    y,
                    area_width,
                    area_height,
                    heading: &heading,
                    rgb,
                    brightness: current.brightness * 100.0,
                    speed: current.speed,
                    direction: u32::from(current.reverse),
                    allow_color,
                    show_speed,
                    show_direction,
                });
            });

        let refresh_preview = {
            let weak_preview = preview.downgrade();
            let weak_summary = summary.downgrade();
            let state = state.clone();
            move || {
                if let Some(preview) = weak_preview.upgrade() {
                    preview.queue_draw();
                }
                if let Some(summary) = weak_summary.upgrade() {
                    summary.set_text(&format_summary(&state.borrow()));
                }
            }
        };

        let popover = {
            let state_color = state.clone();
            let refresh_color = refresh_preview.clone();
            let state_bright = state.clone();
            let refresh_bright = refresh_preview.clone();
            let state_speed = state.clone();
            let refresh_speed = refresh_preview.clone();
            let state_dir = state.clone();
            let refresh_dir = refresh_preview.clone();
            let state_apply = state.clone();
            let client_apply = client.clone();
            KeyboardPopover::new(
                &preview,
                move |rgb| {
                    {
                        let mut s = state_color.borrow_mut();
                        let idx = if s.zones {
                            s.selected.saturating_sub(1).min(3)
                        } else {
                            0
                        };
                        s.colors[idx] = rgb;
                    }
                    refresh_color();
                },
                move |brightness| {
                    state_bright.borrow_mut().brightness = (brightness / 100.0).clamp(0.0, 1.0);
                    refresh_bright();
                },
                move |speed| {
                    state_speed.borrow_mut().speed = speed;
                    refresh_speed();
                },
                move |direction| {
                    state_dir.borrow_mut().reverse = direction == 1;
                    refresh_dir();
                },
                move || {
                    apply_state(&client_apply, &state_apply.borrow());
                },
            )
        };
        let _ = popover_slot.set(popover);

        hero.append(&preview);
        let preview_bar = gtk::Box::new(gtk::Orientation::Horizontal, 12);
        let play = gtk::ToggleButton::builder()
            .icon_name("media-playback-pause-symbolic")
            .active(true)
            .tooltip_text("Pause preview")
            .build();
        preview_bar.append(&summary);
        preview_bar.append(&play);
        hero.append(&preview_bar);
        widget.append(&hero);

        {
            let state = state.clone();
            let refresh = refresh_preview.clone();
            play.connect_toggled(move |button| {
                let playing = button.is_active();
                button.set_icon_name(if playing {
                    "media-playback-pause-symbolic"
                } else {
                    "media-playback-start-symbolic"
                });
                button.set_tooltip_text(Some(if playing {
                    "Pause preview"
                } else {
                    "Resume preview"
                }));
                state.borrow_mut().playing = playing;
                refresh();
            });
        }
        {
            let state = state.clone();
            let refresh = refresh_preview.clone();
            mode.connect_selected_notify(move |control| {
                state.borrow_mut().effect = control.selected();
                refresh();
            });
        }
        {
            let state = state.clone();
            let weak_mode = mode.downgrade();
            let refresh = refresh_preview;
            kind.connect_selected_notify(move |control| {
                let zones = control.selected() == 1;
                state.borrow_mut().zones = zones;
                if let Some(mode) = weak_mode.upgrade() {
                    mode.set_sensitive(!zones);
                }
                refresh();
            });
        }
        {
            let connection = client.clone();
            let state = state.clone();
            apply.connect_clicked(move |_| {
                apply_state(&connection, &state.borrow());
            });
        }

        Self {
            widget,
            kind,
            mode,
            state,
            preview,
            summary,
            apply,
            previous: RefCell::new(None),
        }
    }

    pub fn update(&self, status: &Status) {
        let effect = status
            .saved
            .get("four_zone_mode")
            .or_else(|| status.values.get("four_zone_mode"))
            .cloned();
        let zones = status
            .saved
            .get("per_zone_mode")
            .or_else(|| status.values.get("per_zone_mode"))
            .cloned();
        let per_zone = status.saved.contains_key("per_zone_mode");
        self.apply.set_sensitive(client::supports(
            status,
            if per_zone {
                "per_zone_mode"
            } else {
                "four_zone_mode"
            },
        ));
        let current = LightingSnapshot {
            effect: effect.clone(),
            zones: zones.clone(),
            per_zone,
        };
        if self.previous.borrow().as_ref() == Some(&current) {
            return;
        }
        *self.previous.borrow_mut() = Some(current);
        let has_effect = effect.is_some();
        if let Some(value) = effect {
            let fields: Vec<u32> = value
                .split(',')
                .filter_map(|part| part.parse().ok())
                .collect();
            if fields.len() == 7 {
                self.mode.set_selected(fields[0].min(7));
                let mut state = self.state.borrow_mut();
                state.effect = fields[0].min(7);
                state.speed = fields[1] as f64;
                state.reverse = fields[3] == 2;
                if !per_zone {
                    state.brightness = (fields[2] as f64 / 100.0).clamp(0.0, 1.0);
                    state.colors[0] = [
                        fields[4] as f64 / 255.0,
                        fields[5] as f64 / 255.0,
                        fields[6] as f64 / 255.0,
                    ];
                }
            }
        }
        if let Some(value) =
            zones.filter(|_| per_zone || !status.saved.contains_key("four_zone_mode"))
        {
            let fields: Vec<_> = value.split(',').collect();
            if fields.len() == 5 {
                let mut state = self.state.borrow_mut();
                for (index, field) in fields.iter().take(4).enumerate() {
                    if per_zone || !has_effect || index > 0 {
                        if let Some(rgb) = lighting::parse_color(field) {
                            state.colors[index] = rgb;
                        }
                    }
                }
                if per_zone {
                    if let Ok(brightness) = fields[4].parse::<f64>() {
                        state.brightness = (brightness / 100.0).clamp(0.0, 1.0);
                    }
                }
            }
        }
        self.kind.set_selected(u32::from(per_zone));
        self.mode.set_sensitive(!per_zone);
        self.state.borrow_mut().zones = per_zone;
        self.summary.set_text(&format_summary(&self.state.borrow()));
        self.preview.queue_draw();
    }
}
