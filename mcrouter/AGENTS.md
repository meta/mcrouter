# mcrouter Agent Instructions

## Flavor Settings System

Use the [McRouter Luna settings guide](facebook/settings/README.md) to choose
an option and flavor, scope a change, and verify the effective value.

- Option types and compiled defaults live in
  [mcrouter_options_list.h](mcrouter_options_list.h) for embedded and standalone
  routers, and [standalone_options_list.h](standalone_options_list.h) for
  standalone-only options.
- Change service policy in Configerator. Start at the consumer's exporter under
  `source/mcrouter/settings/` and follow its imports to the owning rule.
  [Init.cpp](facebook/settings/Init.cpp) maps the supported embedded and
  standalone paths to their config sources. Use runtime settings only for
  values the consumer rereads; startup options do not change on an existing
  router.
- During migration, keep legacy flavor values (`source/mcrouter/flavors/`) in
  sync with the corresponding Luna values for consumers that still compare
  against or fall back to legacy. Init, compare, and apply are gated; a blocking
  mismatch leaves legacy options in use.
- There is no universal CLI-over-Luna order. Embedded callers layer eligible
  explicit overrides before comparing; standalone compares Luna against
  options resolved from the flavor config and launcher arguments. Follow the
  actual consumer path when checking precedence. The [systemd bootstrap](facebook/systemd/mcrouter_bootstrap.py)
  maps specific JustKnobs to flags; there is no generic per-option knob.
- Don't add code overrides for production tuning. Check the effective options
  on a representative router, not just the source config or the compare result.

## OSS Build

- OSS CMakeLists.txt is at `mcrouter/public_tld/CMakeLists.txt`
- OSS stub files (e.g., `mcrouter_sr_deps-impl.h`) provide minimal implementations for open source builds; real implementations are in `mcrouter/facebook/`
- Build output paths like `/fbcode_builder_getdeps/shipit/mcrouter/` map to `fbcode/mcrouter/` in the repo
- When `install(TARGETS ...)` includes targets with `PUBLIC_HEADER` property, add `PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}` to avoid warnings
