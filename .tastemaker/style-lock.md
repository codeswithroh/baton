# Baton style lock

Direction: **Ember Horizon** (rebuilt Dec 12 2026, replaces the Dec 4 graphite
instrument look). Near-black canvas, a dot-matrix "planet" horizon in ember
amber, glass panels with rims lit from the top, big light-weight numerals, and
one page-wide **mood** colour that says what the system is doing.

Grounded in Pinterest references collected Dec 12 2026 (kept out of the repo):
a dot-matrix amber horizon hero (Infera), rim-glow product frames and coloured
step cards (Novacode), physical-AI data-layer landing (Rerun-style), OpenCompute
wireframe, and mission-control dashboards (Artemis mission timeline, mono
analytics dashboard with floating tooltips).

## Mood (the one state bus)
idle ember #f5a524 · push in flight #4cc9ff · committed #34d399 · refused / rolled back #ff5a4e
Set on `:root[data-mood]`; `--mood` is a registered colour property and
transitions over 900 ms. Landing: the hero simulator drives it (horizon, nav
status pill, stage chips, frame rims, cursor light, stack, carets). Console:
the pipeline stamp drives it (header line, mood pill, panel rims, pole glow,
background glow), returning to idle 9 s after a verdict.

## Color contract (dark only)
bg #060607 · surface #0e0e11 / #0f0f12 · surface-2 #16161a
lines rgba(255,255,255,.07) / .12 (console .075 / .14)
text #f4f4f5 · dim #a1a1aa (7.9:1) · faint #8b8b94 (5.8:1 on bg)
ember #f5a524 (brand, warn) · flight #4cc9ff · ok #34d399 · bad #ff5a4e · crash accent #a78bfa
Text on any state fill is #060607. Dimmed headline words #6e6e78 are display-size only.

## Type
Geist 300–600 (UI, display numerals) + Geist Mono (labels, logs, versions) +
Instrument Serif italic for one accent phrase per headline. Numbers tabular.
Labels: 11px mono uppercase, .12–.14em tracking.

## Shape & depth
Pills (999px) for buttons, chips, stamps; 14–22px radius for cards and frames.
Depth from gradient rims and coloured glows, not drop shadows.

## Motion
Landing: Lenis + GSAP ScrollTrigger, pinned protocol stack, canvas horizon
(tilts with the pole, swells under the cursor, rings on handoff).
Console: no scroll motion; state transitions 200–500 ms; a handoff sends one
ring across the panels outward from the upgrade pipeline (delay ∝ distance).
prefers-reduced-motion respected everywhere.
