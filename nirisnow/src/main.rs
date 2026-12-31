//! nirisnow: снегопад поверх niri с сугробами на окнах.

mod config;
mod niri;
mod physics;
mod renderer;

use std::time::{Duration, Instant};

use anyhow::{Context, Result};
use smithay_client_toolkit::{
    compositor::{CompositorHandler, CompositorState, FrameCallbackData, Region},
    delegate_registry,
    output::{OutputHandler, OutputState},
    reexports::{
        calloop::{
            channel,
            timer::{TimeoutAction, Timer},
            EventLoop,
        },
        calloop_wayland_source::WaylandSource,
    },
    registry::{ProvidesRegistryState, RegistryState},
    registry_handlers,
    shell::{
        wlr_layer::{
            Anchor, KeyboardInteractivity, Layer, LayerShell, LayerShellHandler, LayerSurface,
            LayerSurfaceConfigure,
        },
        WaylandSurface,
    },
};
use wayland_client::{
    globals::registry_queue_init,
    protocol::{wl_output, wl_surface},
    Connection, Proxy, QueueHandle,
};

use crate::{
    config::Config,
    niri::{State, Tracker},
    physics::{Cap, Snow, Sprite},
    renderer::{Renderer, Target},
};

/// Всё, что относится к одному монитору.
struct Screen {
    output: wl_output::WlOutput,
    layer: LayerSurface,
    scale: i32,
    /// Логический размер из configure; `None`, пока композитор не ответил.
    size: Option<(u32, u32)>,
    target: Option<Target>,
    snow: Option<Snow>,
    outlines: Vec<niri::Rect>,
    paused: bool,
    /// Ошибки рендера подряд: одиночный сбой переживаем, серию нет.
    failures: u32,
    /// Прозрачный кадр при паузе уже отправлен.
    cleared: bool,
    waiting_frame: Option<Instant>,
    last_frame: Option<Instant>,
    last_step: Instant,
}

struct App {
    cfg: Config,
    registry: RegistryState,
    outputs: OutputState,
    compositor: CompositorState,
    layer_shell: LayerShell,
    renderer: Renderer,
    screens: Vec<Screen>,
    niri: State,
    tracker: Tracker,
    mode_reported: bool,
    sprites: Vec<Sprite>,
    holiday: HolidaySession,
}

// Dates are local calendar dates, not UTC or a recurring December rule.
fn holiday_date(year: i32, month: i32, day: i32) -> bool {
    (year == 2026 && month == 12 && day == 31)
        || (year == 2027 && month == 1 && (1..=7).contains(&day))
}

fn local_holiday_date() -> bool {
    // SAFETY: localtime_r writes into a valid tm; a null result is handled.
    unsafe {
        let raw = libc::time(std::ptr::null_mut());
        if raw == -1 {
            return false;
        }
        let mut tm = std::mem::MaybeUninit::<libc::tm>::uninit();
        if libc::localtime_r(&raw, tm.as_mut_ptr()).is_null() {
            return false;
        }
        let tm = tm.assume_init();
        holiday_date(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday)
    }
}

struct HolidaySession {
    played: bool,
    preview: bool,
    in_season: bool,
    check_after: Instant,
    start_after: Instant,
    first_attempt: Option<Instant>,
}

impl HolidaySession {
    fn new(preview: bool) -> Self {
        let now = Instant::now();
        Self {
            played: false,
            preview,
            in_season: false,
            check_after: now,
            start_after: now + Duration::from_secs_f32(4.5),
            first_attempt: None,
        }
    }

    fn enabled(&mut self, now: Instant, cfg: &Config) -> bool {
        if now >= self.check_after {
            self.in_season = self.preview || local_holiday_date();
            self.check_after = now + Duration::from_secs(1);
        }
        cfg.holiday_2027 && self.in_season
    }

    fn try_start(&mut self, now: Instant, snow: &mut Snow, cfg: &Config) -> bool {
        if self.played || now < self.start_after || !self.in_season || !cfg.holiday_2027 {
            return false;
        }
        // Respect very sparse user configurations; after a short wait do not
        // keep trying to construct invisible or illegible digits all session.
        let first = *self.first_attempt.get_or_insert(now);
        if now - first > Duration::from_secs(8) {
            self.played = true;
            return false;
        }
        // Reinstalled/new process caps start empty. On an output with usable
        // roofs let normal snowfall accumulate for ~9s total, still inside
        // the existing eligibility deadline. Preview and roofless outputs
        // retain their earlier timing.
        if !self.preview && now < self.start_after + Duration::from_secs_f32(4.5)
            && snow.has_exposed_roof(cfg) {
            return false;
        }
        if snow.start_holiday(cfg) {
            // Midnight may have passed between the periodic checks. This is
            // still before the first rendered frame, so cancellation is silent.
            if !self.preview && !local_holiday_date() {
                snow.cancel_holiday();
                self.in_season = false;
                return false;
            }
            self.played = true;
            return true;
        }
        false
    }
}

impl App {
    fn add_screen(&mut self, qh: &QueueHandle<Self>, output: wl_output::WlOutput) {
        if self.screens.iter().any(|s| s.output == output) {
            return;
        }
        let surface = self.compositor.create_surface(qh);
        // Пустой input region: все клики и скролл проходят сквозь снег.
        match Region::new(&self.compositor) {
            Ok(region) => surface.set_input_region(Some(region.wl_region())),
            Err(e) => {
                // Без него оверлей перехватывал бы мышь — лучше не показываться вовсе.
                eprintln!("nirisnow: нет wl_region ({e}), монитор пропущен");
                return;
            }
        }
        let layer = self.layer_shell.create_layer_surface(
            qh,
            surface,
            Layer::Overlay,
            Some("nirisnow"),
            Some(&output),
        );
        layer.set_anchor(Anchor::TOP | Anchor::BOTTOM | Anchor::LEFT | Anchor::RIGHT);
        layer.set_exclusive_zone(-1);
        layer.set_keyboard_interactivity(KeyboardInteractivity::None);
        layer.set_size(0, 0);
        layer.commit();

        self.screens.push(Screen {
            output,
            layer,
            scale: 1,
            size: None,
            target: None,
            snow: None,
            outlines: Vec::new(),
            paused: false,
            failures: 0,
            cleared: false,
            waiting_frame: None,
            last_frame: None,
            last_step: Instant::now(),
        });
    }

    fn remove_screen(&mut self, index: usize) {
        let mut screen = self.screens.remove(index);
        if let Some(target) = screen.target.take() {
            self.renderer.destroy_target(target);
        }
    }

    /// Пересчитывает окна на всех мониторах (после событий niri или смены размера).
    fn refresh_scenes(&mut self) {
        self.tracker.update_mode(&self.niri);
        for screen in &mut self.screens {
            let (Some(snow), Some(info)) =
                (screen.snow.as_mut(), self.outputs.info(&screen.output))
            else {
                continue;
            };
            let name = info.name.unwrap_or_default();
            let scene = self
                .tracker
                .scene(&self.niri, &name, snow.size(), &self.cfg.layout);
            if screen.paused && !scene.fullscreen {
                screen.last_step = Instant::now();
                screen.cleared = false;
            }
            if screen.paused != scene.fullscreen {
                eprintln!("nirisnow: {name}: fullscreen = {}", scene.fullscreen);
            }
            screen.paused = scene.fullscreen;
            if self.niri.overview_open {
                snow.cancel_holiday();
            }
            screen.outlines = if self.cfg.debug_outlines {
                scene.windows.iter().map(|w| w.rect).collect()
            } else {
                Vec::new()
            };
            snow.set_scene(&scene, &self.cfg);
            snow.forget_closed(|id| self.niri.windows.contains_key(&id));
        }
        if !self.mode_reported && !self.niri.windows.is_empty() {
            self.mode_reported = true;
            if self.tracker.exact {
                eprintln!("nirisnow: niri отдаёт позиции окон — точный режим");
            } else {
                eprintln!(
                    "nirisnow: этот niri не отдаёт позиции тайловых окон — приближённый режим.\n\
                     nirisnow: проверьте секцию [layout] в конфиге (debug_outlines = true поможет)"
                );
            }
        }
    }

    fn tick(&mut self, qh: &QueueHandle<Self>) {
        let now = Instant::now();
        let palette = self.cfg.palette();
        let holiday_enabled = self.holiday.enabled(now, &self.cfg);
        let scene_ready = !self.niri.workspaces.is_empty() && !self.niri.overview_open;
        for screen in &mut self.screens {
            let (Some(size), Some(snow)) = (screen.size, screen.snow.as_mut()) else {
                continue;
            };
            if !holiday_enabled || screen.paused || self.niri.overview_open {
                snow.cancel_holiday();
            }
            // Ждём, пока композитор попросит следующий кадр. Таймаут — на случай,
            // если callback потерялся (например, после выключения монитора).
            if screen
                .waiting_frame
                .is_some_and(|t| now - t < Duration::from_secs(1))
            {
                continue;
            }
            // A lost frame callback may mean an inactive/off display. Do not
            // play on it and do not resume a partly seen animation on wake.
            let frame_live = screen.waiting_frame.is_none()
                && screen.last_frame.is_some_and(|t| now.saturating_duration_since(t) < Duration::from_millis(500));
            if screen.waiting_frame.is_some() {
                snow.cancel_holiday();
            }
            if screen.paused && screen.cleared {
                continue;
            }
            let physical = (size.0 as i32 * screen.scale, size.1 as i32 * screen.scale);
            let surface = screen.layer.wl_surface();
            if screen.target.is_none() {
                match self.renderer.create_target(surface, physical.0, physical.1) {
                    Ok(t) => screen.target = Some(t),
                    Err(e) => {
                        eprintln!("nirisnow: {e:#}");
                        std::process::exit(1);
                    }
                }
            }
            let Some(target) = screen.target.as_mut() else {
                continue;
            };

            let dt = (now - screen.last_step).as_secs_f32().min(0.05);
            screen.last_step = now;

            let mut caps: Vec<&Cap> = Vec::new();
            if screen.paused {
                self.sprites.clear();
            } else {
                snow.step(dt, &self.cfg);
                // A newly configured monitor may not have an active workspace
                // in the IPC snapshot yet. Never play on that placeholder.
                if holiday_enabled && scene_ready && frame_live && !self.holiday.played {
                    let eligible_output = self.outputs.info(&screen.output)
                        .and_then(|info| info.name)
                        .is_some_and(|name| self.niri.workspaces.values().any(|ws|
                            ws.is_active && ws.output.as_deref() == Some(name.as_str())));
                    if eligible_output {
                        self.holiday.try_start(now, snow, &self.cfg);
                    }
                }
                snow.sprites(&mut self.sprites);
                caps.extend(snow.caps.values());
            }
            let outlines: &[niri::Rect] = if screen.paused { &[] } else { &screen.outlines };

            surface.set_buffer_scale(screen.scale);
            surface.frame(qh, FrameCallbackData(surface.clone()));
            screen.waiting_frame = Some(now);
            match self.renderer.draw(
                target,
                snow.size(),
                physical,
                &palette,
                &self.sprites,
                &caps,
                outlines,
            ) {
                Ok(()) => {
                    screen.failures = 0;
                    screen.cleared = screen.paused;
                }
                Err(e) => {
                    screen.failures += 1;
                    eprintln!(
                        "nirisnow: ошибка рендера ({} подряд): {e:#}",
                        screen.failures
                    );
                    if screen.failures >= 30 {
                        eprintln!("nirisnow: рендер не восстанавливается, выхожу");
                        std::process::exit(1);
                    }
                }
            }
        }
    }

    fn screen_of(&mut self, surface: &wl_surface::WlSurface) -> Option<&mut Screen> {
        self.screens
            .iter_mut()
            .find(|s| s.layer.wl_surface().id() == surface.id())
    }
}

impl CompositorHandler for App {
    fn scale_factor_changed(
        &mut self,
        _: &Connection,
        _: &QueueHandle<Self>,
        surface: &wl_surface::WlSurface,
        factor: i32,
    ) {
        if let Some(screen) = self.screen_of(surface) {
            if screen.scale != factor.max(1) {
                if let Some(snow) = &mut screen.snow {
                    snow.cancel_holiday();
                }
                screen.last_frame = None;
            }
            screen.scale = factor.max(1);
            screen.cleared = false;
        }
    }

    fn frame(
        &mut self,
        _: &Connection,
        _: &QueueHandle<Self>,
        surface: &wl_surface::WlSurface,
        _: u32,
    ) {
        if let Some(screen) = self.screen_of(surface) {
            screen.waiting_frame = None;
            screen.last_frame = Some(Instant::now());
        }
    }

    fn transform_changed(
        &mut self,
        _: &Connection,
        _: &QueueHandle<Self>,
        _: &wl_surface::WlSurface,
        _: wl_output::Transform,
    ) {
    }

    fn surface_enter(
        &mut self,
        _: &Connection,
        _: &QueueHandle<Self>,
        _: &wl_surface::WlSurface,
        _: &wl_output::WlOutput,
    ) {
    }

    fn surface_leave(
        &mut self,
        _: &Connection,
        _: &QueueHandle<Self>,
        _: &wl_surface::WlSurface,
        _: &wl_output::WlOutput,
    ) {
    }
}

impl OutputHandler for App {
    fn output_state(&mut self) -> &mut OutputState {
        &mut self.outputs
    }

    fn new_output(&mut self, _: &Connection, qh: &QueueHandle<Self>, output: wl_output::WlOutput) {
        self.add_screen(qh, output);
    }

    fn update_output(&mut self, _: &Connection, _: &QueueHandle<Self>, _: wl_output::WlOutput) {
        self.refresh_scenes();
    }

    fn output_destroyed(
        &mut self,
        _: &Connection,
        _: &QueueHandle<Self>,
        output: wl_output::WlOutput,
    ) {
        if let Some(i) = self.screens.iter().position(|s| s.output == output) {
            self.remove_screen(i);
        }
    }
}

impl LayerShellHandler for App {
    fn closed(&mut self, _: &Connection, _: &QueueHandle<Self>, layer: &LayerSurface) {
        if let Some(i) = self
            .screens
            .iter()
            .position(|s| s.layer.wl_surface() == layer.wl_surface())
        {
            self.remove_screen(i);
        }
    }

    fn configure(
        &mut self,
        _: &Connection,
        _: &QueueHandle<Self>,
        layer: &LayerSurface,
        configure: LayerSurfaceConfigure,
        _: u32,
    ) {
        let (w, h) = configure.new_size;
        if w == 0 || h == 0 {
            return;
        }
        let Some(i) = self
            .screens
            .iter()
            .position(|s| s.layer.wl_surface() == layer.wl_surface())
        else {
            return;
        };
        let screen = &mut self.screens[i];
        if screen.size != Some((w, h)) {
            screen.size = Some((w, h));
            screen.snow = Some(Snow::new(w as f32, h as f32, &self.cfg, fastrand::u64(..)));
            screen.cleared = false;
            screen.last_frame = None;
            self.refresh_scenes();
        }
    }
}

impl ProvidesRegistryState for App {
    fn registry(&mut self) -> &mut RegistryState {
        &mut self.registry
    }
    registry_handlers![OutputState];
}

delegate_registry!(App);
smithay_client_toolkit::delegate_dispatch2!(App);

/// Диагностика: что программа видит через IPC.
fn check(cfg: &Config) -> Result<()> {
    let version = niri::request("Version")?;
    println!("niri: {}", version["Version"].as_str().unwrap_or("?"));

    let mut state = State::default();
    let workspaces = niri::request("Workspaces")?;
    state.apply(
        &serde_json::json!({"WorkspacesChanged": {"workspaces": workspaces["Workspaces"]}}),
    )?;
    let windows = niri::request("Windows")?;
    state.apply(&serde_json::json!({"WindowsChanged": {"windows": windows["Windows"]}}))?;
    let outputs = niri::request("Outputs")?;

    let mut tracker = Tracker::default();
    tracker.update_mode(&state);
    println!(
        "режим: {}",
        if tracker.exact {
            "точный (niri отдаёт позиции тайлов)"
        } else {
            "приближённый (позиции тайлов вычисляются по [layout])"
        }
    );
    for (name, output) in outputs["Outputs"]
        .as_object()
        .context("нет списка мониторов")?
    {
        let logical = &output["logical"];
        let (Some(w), Some(h)) = (logical["width"].as_f64(), logical["height"].as_f64()) else {
            println!("{name}: выключен");
            continue;
        };
        let scene = tracker.scene(&state, name, (w as f32, h as f32), &cfg.layout);
        println!("{name}: {w}x{h}, fullscreen: {}", scene.fullscreen);
        for win in scene.windows {
            let r = win.rect;
            println!("  окно {}: x={} y={} {}x{}", win.id, r.x, r.y, r.w, r.h);
        }
    }
    Ok(())
}

fn run(cfg: Config, preview: bool) -> Result<()> {
    let conn = Connection::connect_to_env().context("нет Wayland-сессии")?;
    let (globals, queue) = registry_queue_init(&conn)?;
    let qh = queue.handle();

    // SAFETY: соединение `conn` живёт дольше, чем `app` с рендером.
    let renderer = unsafe { Renderer::new(conn.backend().display_ptr().cast())? };
    let mut app = App {
        registry: RegistryState::new(&globals),
        outputs: OutputState::new(&globals, &qh),
        compositor: CompositorState::bind(&globals, &qh).context("нет wl_compositor")?,
        layer_shell: LayerShell::bind(&globals, &qh)
            .context("композитор не поддерживает wlr-layer-shell")?,
        renderer,
        screens: Vec::new(),
        niri: State::default(),
        tracker: Tracker::default(),
        mode_reported: false,
        sprites: Vec::new(),
        holiday: HolidaySession::new(preview),
        cfg,
    };

    let mut event_loop: EventLoop<App> = EventLoop::try_new()?;
    let handle = event_loop.handle();
    WaylandSource::new(conn.clone(), queue)
        .insert(handle.clone())
        .map_err(|e| anyhow::anyhow!("{e}"))?;

    let (tx, rx) = channel::channel();
    niri::spawn(tx)?;
    handle
        .insert_source(rx, |event, _, app: &mut App| {
            if let channel::Event::Msg(state) = event {
                app.niri = state;
                app.refresh_scenes();
            }
        })
        .map_err(|e| anyhow::anyhow!("{e}"))?;

    let frame = Duration::from_secs_f64(1.0 / f64::from(app.cfg.fps));
    let tick_qh = qh.clone();
    handle
        .insert_source(Timer::immediate(), move |deadline, _, app: &mut App| {
            app.tick(&tick_qh);
            // Отсчитываем от прошлого срока, чтобы FPS не «уплывал».
            let next = (deadline + frame).max(Instant::now());
            TimeoutAction::ToInstant(next)
        })
        .map_err(|e| anyhow::anyhow!("{e}"))?;

    loop {
        event_loop.dispatch(None, &mut app)?;
    }
}

/// Автозапуск из niri теряет stderr, и причину вылета не узнать.
/// Если вывод не в терминал, пишем его в `~/.local/state/nirisnow/nirisnow.log`.
fn log_to_file_unless_tty() {
    use std::os::fd::AsRawFd;
    // SAFETY: isatty безопасен для любого дескриптора.
    if unsafe { libc::isatty(2) } == 1 {
        return;
    }
    let Some(dir) = std::env::var_os("XDG_STATE_HOME")
        .filter(|v| !v.is_empty())
        .map(std::path::PathBuf::from)
        .or_else(|| {
            std::env::var_os("HOME").map(|h| std::path::PathBuf::from(h).join(".local/state"))
        })
        .map(|d| d.join("nirisnow"))
    else {
        return;
    };
    let file = std::fs::create_dir_all(&dir)
        .and_then(|()| std::fs::File::create(dir.join("nirisnow.log")));
    if let Ok(file) = file {
        // SAFETY: fd файла валиден, 2 это stderr.
        unsafe { libc::dup2(file.as_raw_fd(), 2) };
    }
}

fn main() -> Result<()> {
    let mut args = std::env::args().skip(1);
    let arg = args.next();
    if let Some(other) = args.next() {
        anyhow::bail!("неизвестный аргумент {other}, см. --help");
    }
    match arg.as_deref() {
        None | Some("--preview-new-year") => {
            log_to_file_unless_tty();
            eprintln!("nirisnow: запуск, pid {}", std::process::id());
            let result = run(Config::load()?, arg.as_deref() == Some("--preview-new-year"));
            if let Err(e) = &result {
                eprintln!("nirisnow: аварийное завершение: {e:#}");
            }
            result
        }
        Some("--check") => check(&Config::load()?),
        Some("--help" | "-h") => {
            println!(
                "nirisnow — снег для niri\n\n  nirisnow          запустить\n  \
                 nirisnow --check  показать, какие окна и где программа видит\n  \
                 nirisnow --preview-new-year  однократное новогоднее поздравление для проверки\n\n\
                 Конфиг: {}",
                Config::path()?.display()
            );
            Ok(())
        }
        Some(other) => anyhow::bail!("неизвестный аргумент {other}, см. --help"),
    }
}

#[cfg(test)]
mod holiday_tests {
    use super::*;

    #[test]
    fn date_window_is_local_inclusive_and_not_annual() {
        for date in [(2026, 12, 31), (2027, 1, 1), (2027, 1, 7)] {
            assert!(holiday_date(date.0, date.1, date.2));
        }
        for date in [(2026, 12, 30), (2027, 1, 8), (2027, 1, 0), (2027, 12, 31), (2028, 1, 1), (2026, 1, 1)] {
            assert!(!holiday_date(date.0, date.1, date.2));
        }
    }

    #[test]
    fn session_gate_does_not_rearm_on_resize_or_another_output() {
        let cfg = Config::default();
        let mut session = HolidaySession::new(true);
        let now = session.start_after;
        let mut first = Snow::new(800.0, 600.0, &cfg, 1);
        let mut resized = Snow::new(1440.0, 900.0, &cfg, 2);
        assert!(session.enabled(now, &cfg));
        assert!(session.try_start(now, &mut first, &cfg));
        first.cancel_holiday();
        assert!(!session.try_start(now + Duration::from_secs(6), &mut resized, &cfg));
    }

    #[test]
    fn session_skips_sparse_output_and_preview_honors_disable() {
        let sparse = Config { flake_count: 0, ..Config::default() };
        let mut session = HolidaySession::new(true);
        let now = session.start_after;
        let mut snow = Snow::new(800.0, 600.0, &sparse, 1);
        assert!(session.enabled(now, &sparse));
        assert!(!session.try_start(now, &mut snow, &sparse));
        assert!(!session.try_start(now + Duration::from_secs(9), &mut snow, &sparse));
        let cfg = Config::default();
        let mut enough = Snow::new(800.0, 600.0, &cfg, 2);
        assert!(!session.try_start(now + Duration::from_secs(10), &mut enough, &cfg));
        let cfg = Config { holiday_2027: false, ..Config::default() };
        let mut disabled = HolidaySession::new(true);
        let now = disabled.start_after;
        assert!(!disabled.enabled(now, &cfg));
        assert!(!disabled.try_start(now, &mut enough, &cfg));
    }
}
