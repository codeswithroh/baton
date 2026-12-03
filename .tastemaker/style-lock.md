# Baton style lock

Direction: flight instrument. Graphite monochrome panels, big tabular numerals,
thin schematic lines, mono labels. Colour only ever means state.

Grounded in Pinterest references collected Dec 4 2026 (images kept out of the
repo): graphite analytics dashboards (dash3, dash10), an amber life-support
instrument panel (ctrl0), a schematic mission topology (ctrl8), and black
schematic dev-tool landing pages (land3, land8, land11).

## Color contract (dark only)
bg #0a0a0b · surface #141416 · surface-2 #1b1b1e · border #2a2a2d · border-strong #3a3a3f
text #ededed · dim #9b9ba1 (7.2:1) · faint #82828a (5.2:1 on bg, 4.8:1 on surface)
signal amber #f2a63b = in flight (9.6:1 on bg) · ok green #3fd68a = committed (10.5:1)
bad red #ff5a4e = refused / rolled back (6.4:1) · on-signal text #0a0a0b
Never put text/dim on amber, green or red fills; use on-signal #0a0a0b.

## Type
Geist (UI) + Geist Mono (labels, numbers, logs), Google Fonts, system fallbacks.
Numbers: tabular-nums. Labels: 11px mono uppercase, .08em tracking.

## Density & spacing
4px base. Dashboard: panel padding 20, gap 12. Landing: sections 128–160px.
Radius 10 panels, 6 controls, 3 chips. No shadows; 1px borders only.

## Motion
Dashboard (app shell): state transitions ≤200ms ease-out, active step pulse,
no scroll motion. Landing: GSAP ScrollTrigger reveals, one pinned protocol beat.
prefers-reduced-motion respected everywhere.
