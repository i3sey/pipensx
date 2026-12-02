---
name: borealis-ui
description: >
  Borealis UI pitfalls and idioms in pipensx. Use when creating or modifying
  Borealis activities, dialogs, AppletFrame headers, Dropdowns, ScrollingFrame
  focus navigation, Settings panels, or Catalog card badges under src/ui/.
---

# Borealis UI in pipensx

Gotchas verified on Nintendo Switch hardware:

- **`brls::AppletFrame` header titles**: `setContentView()` is `protected`.
  Construct `new brls::AppletFrame(root)` and call `frame->setTitle(...)`
  *after* passing `root`. Calling `setTitle()` before `pushContentView(root)`
  leaves the header bar blank.
- **`brls::Dropdown` constructor**: takes 5 arguments —
  `(title, values, onChangeCb, int selected = 0, onDismissCb)`. Omitting
  `selected` fails to compile.
- **D-pad focus across `ScrollingFrame`**: pressing `DOWN` on the last cell
  inside a `brls::ScrollingFrame` will not automatically cross to action buttons
  placed below it. Wire `setCustomNavigationRoute(brls::FocusDirection::DOWN, ...)`
  on the last cell and `UP` on the bottom buttons.
- **Hiding a focused control**: before calling `setVisibility(GONE)` on a button
  that may hold focus (e.g. a Sign Out button inside its own click handler),
  call `brls::Application::giveFocus(...)` to a visible fallback button so focus
  does not strand as a dot artifact.
- **Settings panel sync after child `Activity` pop**: `TabFrame` does not
  re-invoke `SettingsPanel::onShown()` when an overlying `Activity` pops. When a
  child activity can mutate `BooleanCell` settings, pass `applyValues()` (not
  only `refreshDetail()`) as its `onChanged` callback.
- **Catalog base badges**: `patchCatalogInstalledBadge()` updates installed
  state in place. When `!installed`, only clear `baseBadges[row]` if it equals
  the installed badge string — never overwrite unrelated base badges
  (`notUltraNX`, autorun compatibility).
