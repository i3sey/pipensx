# Codebase Map

Quick orientation for agents: where each subsystem lives, its main tests, and the
skill to read before editing.

| Area | Core / App (`src/`) | UI (`src/ui/`) | Key Tests (`tests/`) | Skill / Doc |
| --- | --- | --- | --- | --- |
| **BitTorrent Core (C11)** | `core/{torrent,peer,piece,tracker,dht,mse,metainfo,bencode,net,seed_cache}.c` | — | `test_torrent.c`, `test_peer.c`, `test_piece.c`, `test_tracker.c`, `test_mse.c`, `test_dht_*.c`, `test_seed_cache.c` | — |
| **Downloads & Queue** | `app/{download_manager,add_release,task_files,task_actions,magnet_resolver,web_seed_source,download_list_refresh}.*` | `downloads/{downloads_view,details_activity,download_cell,file_picker,task_files_activity}.*` | `test_download_list.cpp`, `test_add_release.cpp`, `test_queue_controls.cpp`, `test_task_*.cpp`, `test_web_seed*.cpp`, `test_manager.cpp` | `borealis-ui` |
| **Debrid & UltraNX** | `app/{debrid_provider,debrid_transfer,pending_debrid,torbox_*,torrserver_*,realdebrid_*,alldebrid_*,ultranx_*}.*` | `debrid_ui.hpp`, `ultranx_ui.hpp`, `pending_debrid_view.hpp`, `first_run_view.hpp` | `test_debrid_transfer.cpp`, `test_pending_debrid.cpp`, `test_torbox_*.cpp`, `test_realdebrid_*.cpp`, `test_alldebrid_*.cpp`, `test_torrserver_provider.cpp`, `test_ultranx_client.cpp` | `debrid` |
| **Catalog & Metadata** | `app/{catalog_service,catalog_presentation,catalog_refresh,catalog_descriptions,catalog_batch_installer,game_metadata_service,favorites_service}.*` | `catalog/{catalog_view,catalog_grid,catalog_helpers,batch_install}.*`, `detail/{game_detail,torrent_selection,screenshot_viewer}.*` | `test_catalog.cpp`, `test_catalog_descriptions.cpp`, `test_batch_install.cpp`, `test_favorites.cpp`, `test_release_status.cpp` | `borealis-ui` |
| **Installed & Game Updates** | `app/{installed_title_service,game_update_service,game_update_install,nacp_language}.*` | `installed/{my_games_view,installed_view,update_file_chooser}.hpp` | `test_game_update_service.cpp`, `test_update_file_select.cpp`, `test_title_version.cpp` | `libnx`, `borealis-ui` |
| **Retro & Homebrew** | `app/{retro_catalog,retro_emulator,retro_rom,retro_forwarder,homebrew_catalog,port_archive,remote_archive,archive_service}.*` | `retro/{retro_view,retro_download_view}.*`, `homebrew/homebrew_view.*`, `detail/port_install_dialog.hpp` | `test_retro_*.cpp`, `test_homebrew_catalog.cpp`, `test_port_archive.cpp`, `test_remote_archive.cpp`, `test_archive_service.cpp` | `borealis-ui` |
| **Streaming Install & Storage** | `install/{package_stream,install_backend_*,install_journal,content_meta,content_registration,ticket_rights,system_cleanup}.*`, `app/{storage_manager,install_space,install_pacer,stream_ram_budget,stream_budget_arbiter}.*` | `common/{storage_meter,footer_storage}.hpp` | `test_package_stream.cpp`, `test_install_*.cpp`, `test_content_*.cpp`, `test_ticket_rights.cpp`, `test_storage_manager.cpp`, `test_system_cleanup.cpp` | `libnx` |
| **Platform & Switch Runtime** | `platform/{storage,switch_runtime,switch_crashlog,switch_backlight,switch_performance}.*`, `platform/pc/{switch.h,switch_shim.cpp}`, `main_switch.cpp`, `main_pc.c` | `main_frame.hpp`, `home/home_view.hpp`, `theme.hpp`, `common/*` | `test_storage_split.c`, `test_switch_deploy.cpp`, `test_ui_thread_call.cpp` | `libnx`, `borealis-ui` |
| **Settings, Updates & Bug Report** | `app/{app_settings,companion_settings,update_service,update_transaction,nro_relocation,bug_report,autorun_service}.*` | `settings/{settings_view,settings_panels,settings_cells,about_view,bug_report_view,help_view}.*`, `common/qr_view.hpp` | `test_app_settings.cpp`, `test_update_service.cpp`, `test_update_transaction.c`, `test_bug_report.cpp`, `test_bug_report_decode.py`, `test_autorun*.cpp` | `bug-report`, `borealis-ui` |
| **Web Companion** | `app/{web_server,http_server,web_add_queue,torbox_pairing_server}.*`, `resources/web/*` | `common/web_qr.hpp` | `test_web_server.cpp`, `test_http_server.cpp`, `tests/web_companion.cjs` | — |
| **Locales & Packaging** | `resources/i18n/{en-US,es,fr,it,ko,pt-BR,ru,zh-CN}/pipensx.json`, `CMakeLists.txt`, `Makefile.pc` | `ui/i18n.hpp` | `scripts/check_i18n.py`, `scripts/check_web_i18n.py`, `scripts/check_source_lists.py` | — |

## Entry points & scripts

- **Switch build (Docker)**: `make switch-docker` → `build-switch/pipensx.nro`
- **Smart verification**: `python3 scripts/verify.py` (`--quick`, `--switch`, `--dry-run`, `--all`)
- **Local tickets & GitHub issue snapshots**: `python3 scripts/ticket.py` (see [tickets.md](tickets.md) and `tickets/INDEX.md`)
- **Physical Switch control**: `.agents/skills/switch-autopilot/scripts/switch_autopilot.py` (see `switch-autopilot` skill)
