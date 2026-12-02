# 0002. Avoid scrolling lists in user interfaces

- Status: Accepted
- Date: 2026-12-01

## Context

Scrolling lists cause two problems:

- Performance: scrolling is slow on some devices.
- Usability: on devices without a touchscreen, scrolling through many items with keys or a trackball is tedious.

## Decision

User interfaces avoid scrolling lists.

- Use paging where possible, with the previous and next page buttons of the window manager.
- When a long list is unavoidable, such as locale or country selection, add a textual search interface to narrow it down.

## Consequences

- Navigation is faster on devices without a touchscreen and rendering stays cheap on slow devices.
- Apps with long lists need paging logic or a search field, which is more work than a plain list.
- Existing screens with long scrolling lists are not compliant and need to be reworked over time.
