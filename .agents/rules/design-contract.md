---
trigger: always_on
---
# Design Contract Rule

## Contract
- Authoritative UI contract: `design/SPEC.md` (wins over `design/mockups/control-panel.html`) and `docs/specs/2026-11-07-control-panel-design.md`.

## Tokens and icons
- Token source: `design/tokens/colors.json`, generated into `src/Bosun.Panel/Theme/Generated/Light.xaml` and `src/Bosun.Panel/Theme/Generated/Dark.xaml` via `scripts/build-theme.py`.
- App and tray icons live in `design/icon/bosun-256.svg` (checked by `scripts/build-icons.py`); control glyphs come from `src/Bosun.Panel/Theme/Glyphs.cs`.

## Never
- Never add raw `#RRGGBB` or `0xRRGGBB`, hardcoded `rgb()` or `ColorF`, or literal spacing, radius, or font size outside `src/Bosun.Panel/Theme/Generated/Light.xaml` and `src/Bosun.Panel/Theme/Generated/Dark.xaml`.
- Never add an inline unmanaged SVG, an emoji as an icon, a live blur, or an unapproved backdrop.
- Never show status by colour alone, omit an automation name on an icon-only control, or leave a stubbed control without an owner section.

## Static lint
- No static design-lint script is installed yet; verify generated theme and icons with `python scripts/build-theme.py --check` and `python scripts/build-icons.py --check`.

## Rendered check
- Run `pwsh scripts/render-pages.ps1` to render built Bosun Panel views off-screen to `build/renders/`; use `pwsh scripts/capture-window.ps1 -Path <exe> -Out <png>` for live window captures.
