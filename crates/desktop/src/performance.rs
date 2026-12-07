use crate::{
    client::{self, Client},
    curve_editor::CurveEditor,
    telemetry::Snapshot,
};
use gtk::prelude::*;
use predator_core::Status;
use std::{
    cell::{Cell, RefCell},
    rc::Rc,
};

const DEFAULT_MAX_RPM: f64 = 6000.0;

#[derive(Clone, Copy, PartialEq, Eq)]
enum FanMode {
    Automatic,
    Manual,
    Maximum,
}

#[derive(Clone)]
struct FanControl {
    pct: gtk::SpinButton,
    rpm: gtk::SpinButton,
    max_rpm: Rc<Cell<f64>>,
    syncing: Rc<Cell<bool>>,
}

impl FanControl {
    fn new() -> Self {
        let pct = client::spin(0.0, 100.0, 0.0);
        pct.set_width_chars(4);
        let adjustment = gtk::Adjustment::new(0.0, 0.0, 6500.0, 100.0, 500.0, 0.0);
        let rpm = gtk::SpinButton::new(Some(&adjustment), 100.0, 0);
        rpm.set_numeric(true);
        rpm.set_width_chars(5);
        let max_rpm = Rc::new(Cell::new(DEFAULT_MAX_RPM));
        let syncing = Rc::new(Cell::new(false));
        let rpm_target = rpm.clone();
        let sync_pct = syncing.clone();
        let cap_pct = max_rpm.clone();
        pct.connect_value_changed(move |control| {
            if sync_pct.get() {
                return;
            }
            sync_pct.set(true);
            rpm_target.set_value((control.value() / 100.0 * cap_pct.get()).round());
            sync_pct.set(false);
        });
        let pct_target = pct.clone();
        let sync_rpm = syncing.clone();
        let cap_rpm = max_rpm.clone();
        rpm.connect_value_changed(move |control| {
            if sync_rpm.get() {
                return;
            }
            sync_rpm.set(true);
            pct_target.set_value(
                (control.value() / cap_rpm.get() * 100.0)
                    .clamp(0.0, 100.0)
                    .round(),
            );
            sync_rpm.set(false);
        });
        Self {
            pct,
            rpm,
            max_rpm,
            syncing,
        }
    }

    fn widget(&self, title: &str) -> gtk::Box {
        let row = gtk::Box::new(gtk::Orientation::Horizontal, 10);
        let label = gtk::Label::new(Some(title));
        label.set_xalign(0.0);
        label.set_hexpand(true);
        row.append(&label);
        row.append(&self.pct);
        let pct_unit = gtk::Label::new(Some("%"));
        pct_unit.add_css_class("subtle");
        row.append(&pct_unit);
        row.append(&self.rpm);
        let rpm_unit = gtk::Label::new(Some("RPM"));
        rpm_unit.add_css_class("subtle");
        row.append(&rpm_unit);
        row
    }

    fn set_pct(&self, value: f64) {
        self.syncing.set(true);
        let clamped = value.clamp(0.0, 100.0).round();
        self.pct.set_value(clamped);
        self.rpm
            .set_value((clamped / 100.0 * self.max_rpm.get()).round());
        self.syncing.set(false);
    }

    fn set_live_rpm(&self, measured: u32, force_pct: Option<f64>) {
        let rpm = measured as f64;
        if rpm > self.max_rpm.get() {
            self.max_rpm.set(rpm);
            self.rpm.set_range(0.0, (rpm + 500.0).max(6500.0));
        }
        self.syncing.set(true);
        self.rpm.set_value(rpm);
        let pct = force_pct
            .unwrap_or_else(|| (rpm / self.max_rpm.get() * 100.0).clamp(0.0, 100.0).round());
        self.pct.set_value(pct);
        self.syncing.set(false);
    }
}

#[derive(Clone)]
pub struct Performance {
    pub widget: gtk::Box,
    profile: gtk::DropDown,
    choices: Rc<RefCell<Vec<String>>>,
    apply: gtk::Button,
    cpu: FanControl,
    gpu: FanControl,
    fans: gtk::Box,
    manual_box: gtk::Box,
    mode: Rc<Cell<FanMode>>,
    auto_button: gtk::Button,
    manual_button: gtk::Button,
    max_button: gtk::Button,
    curve_profile: gtk::DropDown,
    curve: CurveEditor,
    curve_controls: gtk::Box,
    previous: RefCell<std::collections::BTreeMap<String, String>>,
}

impl Performance {
    pub fn new(client: &Client) -> Self {
        let widget = client::page("Power & performance", "Power profiles and fan curves");
        let profile = gtk::DropDown::from_strings(&[]);
        let profile_card = client::card("Power profile", "Stored separately for AC and battery");
        widget.append(&profile_card);
        client::labeled(&profile_card, "Thermal profile", &profile);
        let choices = Rc::new(RefCell::new(Vec::<String>::new()));
        let apply = client::compact_button("Apply", "object-select-symbolic");
        apply.add_css_class("suggested-action");
        profile_card.append(&apply);
        let selected = profile.clone();
        let profiles = choices.clone();
        let connection = client.clone();
        apply.connect_clicked(move |_| {
            if let Some(profile) = profiles.borrow().get(selected.selected() as usize) {
                connection.set("profile", profile);
            }
        });
        let fans = client::card(
            "Fan control",
            "Live telemetry in automatic mode, or manual speed",
        );
        let shortcuts = gtk::Box::new(gtk::Orientation::Horizontal, 8);
        shortcuts.set_halign(gtk::Align::Start);
        let auto_button = client::compact_button("Automatic", "emblem-system-symbolic");
        let manual_button = client::compact_button("Manual", "preferences-other-symbolic");
        let max_button = client::compact_button("Maximum", "weather-windy-symbolic");
        shortcuts.append(&auto_button);
        shortcuts.append(&manual_button);
        shortcuts.append(&max_button);
        fans.append(&shortcuts);

        let manual_box = gtk::Box::new(gtk::Orientation::Vertical, 10);
        let cpu = FanControl::new();
        let gpu = FanControl::new();
        manual_box.append(&cpu.widget("CPU fan"));
        manual_box.append(&gpu.widget("GPU fan"));
        let manual_apply = client::compact_button("Apply", "object-select-symbolic");
        manual_apply.add_css_class("suggested-action");
        manual_box.append(&manual_apply);
        manual_box.set_sensitive(false);
        fans.append(&manual_box);

        let note = gtk::Label::new(Some(
            "Automatic shows real-time speed. Select Manual to type % or RPM.",
        ));
        note.add_css_class("subtle");
        note.set_wrap(true);
        note.set_xalign(0.0);
        fans.append(&note);
        widget.append(&fans);

        let mode = Rc::new(Cell::new(FanMode::Automatic));
        let apply_mode_ui = {
            let mode = mode.clone();
            let manual_box = manual_box.clone();
            let auto_button = auto_button.clone();
            let manual_button = manual_button.clone();
            let max_button = max_button.clone();
            move |next: FanMode| {
                mode.set(next);
                manual_box.set_sensitive(next == FanMode::Manual);
                for (button, target) in [
                    (&auto_button, FanMode::Automatic),
                    (&manual_button, FanMode::Manual),
                    (&max_button, FanMode::Maximum),
                ] {
                    if next == target {
                        button.add_css_class("mode-active");
                    } else {
                        button.remove_css_class("mode-active");
                    }
                }
            }
        };
        apply_mode_ui(FanMode::Automatic);

        {
            let apply_mode_ui = apply_mode_ui.clone();
            let connection = client.clone();
            auto_button.connect_clicked(move |_| {
                apply_mode_ui(FanMode::Automatic);
                connection.set("fan_speed", "0,0");
            });
        }
        {
            let apply_mode_ui = apply_mode_ui.clone();
            manual_button.connect_clicked(move |_| {
                apply_mode_ui(FanMode::Manual);
            });
        }
        {
            let apply_mode_ui = apply_mode_ui.clone();
            let connection = client.clone();
            let cpu = cpu.clone();
            let gpu = gpu.clone();
            max_button.connect_clicked(move |_| {
                apply_mode_ui(FanMode::Maximum);
                cpu.set_pct(100.0);
                gpu.set_pct(100.0);
                connection.set("fan_speed", "100,100");
            });
        }
        {
            let connection = client.clone();
            let cpu = cpu.clone();
            let gpu = gpu.clone();
            let apply_mode_ui = apply_mode_ui.clone();
            manual_apply.connect_clicked(move |_| {
                let c = cpu.pct.value_as_int();
                let g = gpu.pct.value_as_int();
                if c == 0 && g == 0 {
                    apply_mode_ui(FanMode::Automatic);
                } else if c == 100 && g == 100 {
                    apply_mode_ui(FanMode::Maximum);
                }
                connection.set("fan_speed", format!("{c},{g}"));
            });
        }

        let curve_controls = client::card(
            "Temperature curve",
            "Target fan duty cycle vs. sensor temperature",
        );
        let curve_profile = gtk::DropDown::from_strings(&["Conservative", "Aggressive", "Custom"]);
        client::labeled(&curve_controls, "Fan curve", &curve_profile);
        let curve = CurveEditor::new();
        curve_controls.append(&curve.widget);
        let enable = client::compact_button("Apply curve", "object-select-symbolic");
        enable.add_css_class("suggested-action");
        curve_controls.append(&enable);
        let connection = client.clone();
        let selector = curve_profile.clone();
        let points = curve.text.clone();
        enable.connect_clicked(move |_| {
            let profile = match selector.selected() {
                0 => "conservative",
                1 => "aggressive",
                _ => "custom",
            };
            if profile == "custom" {
                if let Err(error) = predator_core::validate("fan_curve_points", &points.text()) {
                    connection.error(&error);
                    return;
                }
            }
            connection.send(predator_core::Request::ConfigureCurve {
                profile: profile.into(),
                points: points.text().into(),
            });
        });
        widget.append(&curve_controls);
        Self {
            widget,
            profile,
            choices,
            apply,
            cpu,
            gpu,
            fans,
            manual_box,
            mode,
            auto_button,
            manual_button,
            max_button,
            curve_profile,
            curve,
            curve_controls,
            previous: RefCell::new(std::collections::BTreeMap::new()),
        }
    }

    fn set_mode(&self, next: FanMode) {
        self.mode.set(next);
        self.manual_box.set_sensitive(next == FanMode::Manual);
        for (button, target) in [
            (&self.auto_button, FanMode::Automatic),
            (&self.manual_button, FanMode::Manual),
            (&self.max_button, FanMode::Maximum),
        ] {
            if next == target {
                button.add_css_class("mode-active");
            } else {
                button.remove_css_class("mode-active");
            }
        }
    }

    pub fn sample(&self, snapshot: &Snapshot) {
        let mode = self.mode.get();
        if mode == FanMode::Manual {
            return;
        }
        let forced = (mode == FanMode::Maximum).then_some(100.0);
        if let Some(rpm) = snapshot.cpu_fan {
            self.cpu.set_live_rpm(rpm, forced);
        }
        if let Some(rpm) = snapshot.gpu_fan {
            self.gpu.set_live_rpm(rpm, forced);
        }
    }

    pub fn update(&self, status: &Status) {
        let display: Vec<_> = status
            .choices
            .iter()
            .map(|profile| match profile.as_str() {
                "low-power" => "Eco",
                "quiet" => "Quiet",
                "balanced" => "Balanced",
                "balanced-performance" => "Performance",
                "performance" => "Turbo",
                other => other,
            })
            .collect();
        let choices_changed = *self.choices.borrow() != status.choices;
        if choices_changed {
            self.profile
                .set_model(Some(&gtk::StringList::new(&display)));
            *self.choices.borrow_mut() = status.choices.clone();
        }
        let previous = self.previous.borrow();
        let changed = |key: &str| previous.get(key) != status.values.get(key);
        if changed("profile") || choices_changed {
            if let Some(index) = status
                .choices
                .iter()
                .position(|profile| Some(profile) == status.values.get("profile"))
            {
                self.profile.set_selected(index as u32);
            }
        }
        self.apply
            .set_sensitive(client::supports(status, "profile"));
        self.fans
            .set_sensitive(client::supports(status, "fan_speed"));
        self.curve_controls.set_sensitive(
            client::supports(status, "thermal_fan_mode")
                && client::supports(status, "fan_curve_points"),
        );
        if let Some(value) = status
            .values
            .get("fan_speed")
            .filter(|_| changed("fan_speed"))
        {
            let values: Vec<_> = value
                .split(',')
                .filter_map(|value| value.parse::<f64>().ok())
                .collect();
            if values.len() == 2 {
                if values[0] == 0.0 && values[1] == 0.0 {
                    self.set_mode(FanMode::Automatic);
                } else if values[0] >= 100.0 && values[1] >= 100.0 {
                    self.set_mode(FanMode::Maximum);
                    self.cpu.set_pct(100.0);
                    self.gpu.set_pct(100.0);
                } else {
                    self.set_mode(FanMode::Manual);
                    self.cpu.set_pct(values[0]);
                    self.gpu.set_pct(values[1]);
                }
            }
        }
        if let Some(profile) = status
            .values
            .get("fan_curve_profile")
            .filter(|_| changed("fan_curve_profile"))
        {
            self.curve_profile.set_selected(match profile.as_str() {
                "aggressive" => 1,
                "custom" => 2,
                _ => 0,
            });
        }
        if let Some(points) = status
            .values
            .get("fan_curve_points")
            .filter(|_| changed("fan_curve_points"))
        {
            self.curve.update(points);
        }
        drop(previous);
        *self.previous.borrow_mut() = status.values.clone();
    }
}
