# ❄ Hyprsnow

Snow falls across your Wayland desktop. On Hyprland it piles up on tiled and floating windows, tumbles off as you resize them, and scatters when you sweep the pointer through a drift. On Niri, the Rust backend by `//meow` tracks scrolling columns and sheds snow when tiles move. Clicks and keyboard input pass through the overlay.

[Watch the Hyprland demo (30 s, MP4)](https://github.com/tocendence-source/hyprsnow/releases/download/v0.2.0/hyprsnow-v0.2.0-full-showcase.mp4) · [Download source ZIP](https://github.com/tocendence-source/hyprsnow/archive/refs/heads/main.zip) · [По-русски](#установка)

## Quick start

On Arch Linux, extract the source ZIP and run these commands in the directory containing `PKGBUILD`:

~~~sh
sudo pacman -S --needed base-devel
makepkg -si
hyprsnow
~~~

Press Ctrl+C to stop. For everyday use, launch **Hyprsnow** from the applications menu or bind `hyprsnow --toggle` to a shortcut. Launching it again turns the snow off. Use `sudo pacman -R hyprsnow-interactive` to uninstall the package.

### Updating an existing installation

Hyprsnow does not download or install updates on its own. Subscribe to releases on [GitHub](https://github.com/tocendence-source/hyprsnow/releases) if you want update notifications. Stop the running overlay from its existing terminal or with your existing toggle shortcut before replacing its executable.

On Arch/CachyOS, download and extract the new release source, or update a clean Git checkout with `git pull --ff-only`. In the updated source directory, run `makepkg -si` again. If you built and installed manually, repeat the same build and installation commands (including `WITH_NIRI=1` if used). Restart the overlay and check `hyprsnow --version`. Your configuration stays in your home directory; there is no need to replace it.

The [`aur/hyprsnow-interactive-git/PKGBUILD`](aur/hyprsnow-interactive-git/PKGBUILD) is a VCS package recipe in this repository; it is not itself a listing in the public AUR. It fetches the latest main branch on rebuild. The unrelated `hyprsnow` package in the public AUR is not this project.

### Other Linux distributions

Install a C++20 compiler, GNU Make, pkg-config, Wayland development libraries and scanner, wayland-protocols, EGL and GLES development libraries. On Debian/Ubuntu:

~~~sh
sudo apt install build-essential pkg-config libwayland-dev libwayland-bin wayland-protocols libegl-dev libgles-dev
make -j4
./hyprsnow
~~~

Optional `make install` installs to ~/.local. Include ~/.local/bin in your session PATH for the menu shortcut. The build uses the bundled layer-shell protocol XML and needs no network access.

### Niri

The Arch package includes both backends. For a manual build with a recent Rust toolchain, run these commands in the repository root. On Debian/Ubuntu, also install `libxkbcommon-dev`. The first Cargo build downloads the locked dependencies.

~~~sh
make -j4 WITH_NIRI=1
make WITH_NIRI=1 check
make WITH_NIRI=1 install
~~~

Start `hyprsnow` in either session. When NIRI_SOCKET is set the launcher uses the adjacent hyprsnow-niri executable if installed. Use `hyprsnow --check` inside Niri to inspect detected windows and layout accuracy via IPC (it does not test rendering), or `hyprsnow --generic` to force simple snowfall. Stop any running instance before switching modes. Before upgrading from 0.1.x, stop that older instance; 0.2.0 tracks running overlays separately per Wayland display. See the [Niri setup guide](nirisnow/README.md).

## Desktop support

[Shell compatibility and troubleshooting / Совместимость оболочек](COMPATIBILITY.md)

On Hyprland, run `hyprsnow --check-layers` to see which top and overlay surfaces block snow. Caelestia’s transparent drawers and border exclusion are handled automatically. To skip another transparent helper, set `ignore_layers = exact-name, helper-prefix-*` in the config. Replace the examples with your own namespaces. Save to reload. A lone `*` is ignored.


| Session | Behaviour |
| --- | --- |
| Hyprland | Window accumulation, icicles, cursor interaction, workspace tracking and fullscreen pause via Hyprland IPC |
| Niri with Rust backend | Accumulation, icicles, scrolling, tiling and fullscreen pause. No cursor plowing. |
| KDE Plasma Wayland, Sway and other layer-shell compositors | Experimental snowfall only. No window or pointer tracking and no automatic fullscreen pause |
| X11 or Wayland without zwlr_layer_shell_v1 | Unsupported |

Requires EGL and OpenGL ES 3.0. See the [compatibility guide](COMPATIBILITY.md) for what was actually tested. Run `hyprsnow --generic` with the existing instance stopped to force simple snowfall. This mode lays displays out in a virtual horizontal row.

For Hyprland with hyprlang, add this optional shortcut to hyprland.conf:

~~~ini
bind = SUPER SHIFT, S, exec, hyprsnow --toggle
~~~

For Sway, use `bindsym $mod+Shift+s exec hyprsnow --toggle`. In Plasma, add Hyprsnow to Autostart if you want snow at login.

## Happy New Year 2027

From December 31, 2026 through January 7, 2027 (inclusive, local time), all existing visible airborne snowflakes on one active display swirl into a crystalline **2027**. On Hyprland and Niri, exposed snow already resting on window tops joins the rising field as bounded, weighted crystals of real snow. Covered caps, icicles and other displays stay untouched. Where space permits, little ice-blue, champagne and rose fireworks rise on short comet trails as the digits sparkle. As the digits unwind into snowfall, some of the snow lands back on accessible window tops; without exposed surfaces it falls normally. The greeting lasts about 12 seconds and plays at most once per running instance, after a short snowfall warm-up. The fireworks are silent and the overlay stays click-through and respects fullscreen pause.

On Hyprland, sweep the pointer through the digits to scatter the nearby crystals and watch them reform (`mouse = true` required). In Niri, nearby window movement can ripple through the digits instead, without tracking the pointer. Automatic greetings are disabled in generic mode.

To disable the whole greeting or individual effects, set the corresponding option to `false` in `~/.config/hyprsnow/hyprsnow.conf` (or [the Niri TOML config](nirisnow/README.md#новый-год-2027)):

~~~ini
holiday_2027 = true        ; false: disable the greeting
holiday_fireworks = true   ; false: no fireworks
holiday_interaction = true ; false: no interactive scattering
~~~

To preview outside the date range, run `hyprsnow --preview-new-year` in a separate Wayland compositor without another Hyprsnow instance. Keep `holiday_2027 = true`. Stop the preview with Ctrl+C.

## Tune the snowfall

From the source directory, copy the example once. Existing settings are preserved.

~~~sh
dir="${XDG_CONFIG_HOME:-$HOME/.config}/hyprsnow"
mkdir -p "$dir"
cp -n hyprsnow.conf "$dir/hyprsnow.conf"
~~~

Edit that file while Hyprsnow runs. The default is 60 FPS. For a lighter effect try these values:

~~~ini
fps = 30
rate = 80
max_particles = 3000
mouse = false
~~~

## Установка

На Arch Linux распакуйте [архив с исходниками](https://github.com/tocendence-source/hyprsnow/archive/refs/heads/main.zip) и выполните в папке с `PKGBUILD`:

~~~sh
sudo pacman -S --needed base-devel
makepkg -si
hyprsnow
~~~

В пакет Arch входит Rust-версия для Niri от `//meow`. Запуск в обеих средах — `hyprsnow`. Диагностика Niri — `hyprsnow --check`. [Настройка Niri](nirisnow/README.md).

В Hyprland снег оседает на окнах и реагирует на курсор. Для KDE Plasma Wayland и Sway предусмотрен экспериментальный режим простого снегопада. На X11 программа не работает.

Настройки лежат в [hyprsnow.conf](hyprsnow.conf). Скопируй файл в ~/.config/hyprsnow/ и меняй параметры без перезапуска. Для ноутбука попробуй 30 FPS и отключи реакцию на мышь.

### Обновление

Автообновления в программе нет. Закрой работающий снег (Ctrl+C в его терминале или уже настроенной клавишей переключения). Скачай новый исходный архив со [страницы релизов](https://github.com/tocendence-source/hyprsnow/releases) или обнови чистую копию Git через `git pull --ff-only`. Повтори установку: `makepkg -si` для Arch/CachyOS, либо те же команды сборки и установки для других систем. Запусти снег снова и проверь `hyprsnow --version`. Твои настройки останутся на месте. Пакет `hyprsnow` в публичном AUR относится к другому проекту; рецепт нашего `hyprsnow-interactive-git` пока находится в этом репозитории.

## Новый год 2027

С 31 декабря 2026 по 7 января 2027 включительно, по местному времени, все видимые летящие снежинки одного активного монитора закручиваются в вихрь и складываются в ледяные цифры **2027**. В Hyprland и Niri к ним присоединяется снег с открытых верхних границ окон: настоящие сугробы превращаются в ограниченное число снежных частиц. Перекрытый снег, сосульки и другие мониторы не затрагиваются. Там, где есть свободное место, рядом взлетают маленькие голубые, золотистые и розовые салюты с короткими шлейфами, без звука. При распаде цифр часть снега снова оседает на доступных верхних границах окон; если таких нет, снег падает как обычно. Анимация длится около 12 секунд и показывается не более одного раза за запуск после короткого накопления снега. Клики проходят сквозь снег, в полноэкранном режиме поздравление не показывается.

В Hyprland проведи курсором по цифрам, чтобы рассыпать снежинки и посмотреть, как они собираются снова (`mouse = true`). В Niri цифры реагируют на движение окна рядом с ними, без отслеживания курсора. В режиме `--generic` автоматическое поздравление отключено.

`holiday_2027 = false` отключает поздравление, `holiday_fireworks = false` отключает только снежные салюты, `holiday_interaction = false` отключает интерактив. Для просмотра вне праздничных дат запусти `hyprsnow --preview-new-year` в отдельном Wayland-сеансе, где Hyprsnow ещё не запущен, с `holiday_2027 = true`. Ctrl+C завершает просмотр. [Настройки Niri](nirisnow/README.md#новый-год-2027).
