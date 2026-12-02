# 0010. Keyboard and grid navigation for non-touch devices

- Status: Accepted
- Date: 2026-12-01

## Context

Many devices have no touchscreen. Moving the focus through every widget one by one takes many keypresses, and arrow keys toggle checkable widgets.

## Decision

- Groups of related focusable widgets go in a grid navigation container with `lvgl_grid_navigation_add()`. Only the container joins the input group. Left and right move within a group. Up and down move between the rows of a group, and between groups from its first or last row.
- Checkable widgets are never direct input group members. Grid navigation forwards only Enter to them.
- Custom headers put the close button, tabs and actions in grid navigation groups and focus the close button at start when there is no touchscreen.
- Cards taller than the display are focusable so the keys can scroll to them.
- Where possible, the focus moves automatically to where the user is likely to go next. For example, in a form with only selection buttons (pills), the focus jumps to the Next, Submit or OK button once the user makes a selection.

## Consequences

- Reaching widgets takes few keypresses and nothing toggles by accident.
- Common flows need fewer keypresses, because the focus is already where the user goes next.
- Every screen must be built with navigation groups, which is extra work.
