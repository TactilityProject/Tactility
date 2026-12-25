# 0008. Rebuild windows when they resurface

- Status: Superseded by 0046
- Date: 2026-12-01

## Context

Widgets of windows that are not visible use memory that is scarce on small devices.

## Decision

Only the topmost window has live widgets. Burying a window deletes its widget tree and resurfacing it rebuilds the tree through `create_widgets`.

- `create_widgets` can run on another app's thread, so it only rebuilds already-committed state. State transitions belong in the app's own `main()` event loop.
- Apps that keep widget pointers use `window_manager_create_ext()` with a `destroy_widgets` callback that clears them.

## Consequences

- Lower memory use.
- Widget pointers dangle after burying, and apps must clear them and skip updates while cleared.
- Rebuilding costs time when returning to a window.
