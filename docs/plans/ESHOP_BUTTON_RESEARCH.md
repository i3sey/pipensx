# Research: замена кнопки eShop на PyPenSX, иконка, текст экрана установки

Дата: 2026-12-22. Консоль: FW 22.5.0, Atmosphère 1.12.2-master, sys-autopilot-plus.

## TL;DR

| Задача | Вердикт | Способ |
|---|---|---|
| Кнопка eShop → PyPenSX | ✅ Реально | Override applet'а, который запускает кнопка (на FW 22.5.0 это web-апплет `0100000000001042` systemWeb, до FW 22 — ShopN `010000000000100B`) |
| Своё имя/иконка на HOME | ✅ Реально | Forwarder-NSP (hbloader exefs + `romfs/nextNroPath`), name+icon из NACP — без тем |
| Иконка круглой кнопки eShop | ⚠️ Частично | Один файл LayeredFS: diffpatch `ResidentMenu.szs` (текстура `RdtIcoShop^s`), конфликтует с темой пользователя, обновления прошивки могут сломать |
| Текст системного экрана установки («осталось времени») | ⚠️ Частично | Только через qlaunch romfs (msbt-строки) — та же история с темами. Свой UI внутри pipensx — без ограничений |

## 1. Кнопка eShop → наше приложение

### Что происходит при нажатии
- qlaunch (HOME, `0100000000001000`) при нажатии круглой кнопки eShop **не запускает game-title**. До FW 21.x включительно — LibraryApplet **ShopN `010000000000100B`** (web-апплет NetFront NX → eshop.nintendo.net). На **FW 22.0.0+** ShopN и LibAppletWeb **застаблены**, кнопка открывает новый **systemWeb-апплет `0100000000001042`** (проверено на консоли: фатальный краш `2210-1024, Program: 0100000000001042` при попытке eShop на FW 22.5.0 — сам факт краша подтверждает, что это отдельный applet-процесс).
- `0100000000010000` — **не** eShop (это первая игра, Super Mario Odyssey). Не перепутать.

### Механика Atmosphère (подтверждено исходниками ams `ldr_meta.cpp` / `cfg_override.board.nintendo_nx.inc`)
- Любой ProgramId можно HBL-override'ить: в `override_config.ini` → `[hbl_config]` до 8 слотов `program_id_N` / `override_key_N`. При совпадении program id + клавиши loader подменяет exefs процесса на `/atmosphere/hbl.nsp` (hbloader), hbloader грузит NRO.
- Альтернатива — exefs-override конкретного тайтла: положить свой `exefs.nsp` (или loose `main`+`main.npdm`) в `/atmosphere/contents/<program_id>/exefs/` — loader подменит код, не трогая остальное. Это **легальный, документированный** механизм («replacement of applets, system modules, or even games with homebrew versions» — docs Atmosphère).

### Рецепт (FW 22.5.0)
Вариант A (с кнопки eShop → hbmenu → pipensx):
```ini
; /atmosphere/config/override_config.ini, [hbl_config]
program_id_0=0100000000001042   ; или 010000000000100B на FW <22
override_key_0=                  ; пусто = always-on override
path=atmosphere/hbl.nsp
```
Вариант B (сразу pipensx, без hbmenu): свой hbloader-бинарник (форк nx-hbloader с `DEFAULT_NRO=sdmc:/switch/pipensx/pipensx.nro`) в `/atmosphere/contents/0100000000001042/exefs.nsp`. Форвардеры (sphaira, TooTallNate/switch-nsp-forwarder) делают ровно это для games; здесь то же самое для applet.

Плюсы: не трогает плитки игр, не требует тем, переживает обновления pipensx (обновляется только NRO на SD).
Минусы/риски: перехват systemWeb-апплета затронет **все** вызовы этого апплета (не только eShop-кнопку — но на практике systemWeb дергается в основном из eShop-кнопки); hbloader в applet-mode — ограниченная память (настраивается `hbloader!applet_heap_size` в system_settings.ini), нужен applet-совместимый режим pipensx (уже в планах). Прошивка обновится — ID апплетов надо перепроверять.

### Эмпирика на консоли (2026-12-22)
- Кнопка eShop жива на FW 22.5.0 (открылся выбор пользователя «Кто пользуется Nintendo eShop?»).
- После выбора пользователя eShop (systemWeb 0100000000001042) **упал в фатальную ошибку** `2210-1024 (0x800d2)` — известный крэш браузерных апплетов при нехватке памяти (Atmosphère release notes это упоминают). Консоль сейчас висит на фатальном экране — нужно физически нажать POWER (виртуальный POWER через API не работает; скриншот захвачен через `?stack=default`).
- Замечание для эксперимента: в web-апплете обычный `/screenshot` даёт `500 capture failed rc=0xe0ce`, работает только `?stack=default`.

## 2. Иконка/имя (HOME)

### Плитка-форвардер (рекомендуемый путь, без тем)
- exefs = hbloader (или форк с авто-load NRO), romfs = `nextNroPath` (`sdmc:/switch/pipensx/pipensx.nro`) + `nextArgv`; title id по детерминированной схеме sphaira: `0x0100000000000000 | (SHA256(nro_path+args)[0:8] & 0x00FFFFFFFFFFF000)`.
- Имя/автор/версия — `control.nacp`; иконка — `control/icon_AmericanEnglish.dat` **256×256 JPEG < 128 KiB** (иначе «?»).
- У pipensx уже есть вся инфраструктура: `vendor/autorun-forwarder` (HBL-style loader, NSO+NPDM, in-memory NSP export через InstallBackend) + `retro_forwarder.hpp` API. Осталось сгенерировать форвардер для самого pipensx и установить через родной InstallBackend.
- Приложение при этом запускается в **Application-режиме** (полная память) — текущий pipensx работает как есть.

### Иконка кнопки eShop (если всё же хотим менять саму круглую кнопку)
- Файл: `ResidentMenu.szs` внутри romfs qlaunch (`0100000000001000`), панель `blyt/RdtBtnShop.bflyt`, текстура `timg: RdtIcoShop^s` (64×56, white+alpha). SwitchThemeInjector умеет: `PatchAppletIcon()` / texture replacement «shop» / «album».
- Доставка: **одиночный файл** `/atmosphere/contents/0100000000001000/romfs/lyt/ResidentMenu.szs` (LayeredFS аддитивный, остальное падает сквозь). Это не «тяжёлая тема» — один файл.
- Конфликт: если у пользователя стоит кастомная тема, патчащая ResidentMenu.szs — файлы не стакаются, перезаписывают друг друга. Решение: строить диффпатч поверх УСТАНОВЛЕННОЙ темы пользователя (или поставляться как часть nxtheme).
- Риск: ResidentMenu.szs привязан к версии прошивки — при мажорном обновлении FW может крашнуть HOME (2168-0002), нужен пересбор под новую FW.
- Переименование подписи кнопки: `romfs/message/<lang>/qlaunch.msbt.szs`, ключ `RdtSystemTitle_Shop` — тоже одиночный файл.

## 3. Системный экран установки (qlaunch, «осталось времени»)

- Экран рисует **qlaunch**, данные — из ns/ncm (`ncm::InstallProgress` = state/installed_size/total_size; download-task metadata из nim/bgtc даёт «time remaining» для eShop-загрузок). bgtc в libnx **не реализован**, кастомный прогресс на плитку HOME не передать.
- pipensx уже умеет вызывать native-путь (sysmodule nim-эмулятор → Horizon сам качает) — вот тогда и видно системный экран.
- Настройка текста: строки экрана загрузки лежат в `romfs/message/<lang>/*.msbt.szs` (qlaunch.msbt.szs и соседние — какой именно ключ за «time remaining» на FW 22.5.0, надо снять дамп romfs с консоли и посмотреть). Меняется тем же одиночным файловым override, что и иконка — с теми же ограничениями (конфликт с темами, привязка к FW).
- Скорость загрузки системный экран **не показывает** и добавить её туда без правки layout'а (szs) нельзя. Правдоподобная альтернатива: оставлять системный экран как есть, а «Скачивается через PyPenSX + средняя скорость» рисовать в своём UI (поле `speed_install`, ключи i18n уже есть).

## 4. Что дальше (план внедрения)

1. **Быстрая победа**: форвардер-NSP для pipensx (имя+иконка на HOME, Application-режим, полная память). Инфраструктура в репо уже есть.
2. **Кнопка eShop**: после applet-совместимости pipensx — вариант B (свой hbloader в `/atmosphere/contents/0100000000001042/exefs.nsp`). Тестировать на консоли с возможностью быстро откатиться (удалить каталог contents).
3. **Иконка кнопки / текст установки**: снять дамп romfs qlaunch с консоли (через DBI, он установлен), найти `RdtIcoShop^s` и msbt-ключи экрана загрузки, собрать одиночные overlay-файлы. Сначала без тем, потом опционально научиться мержить с темой пользователя.
4. Не забыть: `python3 scripts/check_i18n.py` при правке локалей.

## Источники
- Atmosphère docs: loader.md (exefs/romfs replacement), configurations.md (override_config.ini), loader source `ldr_meta.cpp`, `cfg_override.board.nintendo_nx.inc` (ProgramId'ы апплетов: Qlaunch=0x1000, Shop=0x100B, PhotoViewer=0x100D, Web=0x100A, systemWeb=0x1042).
- switchbrew: Title_list, Applet_Manager_services, NS_services, NACP, Homebrew_ABI.
- nx-hbloader main.c (DEFAULT_NRO, applet_heap_size, nextNroPath ABI).
- SwitchThemeInjector (PatchTemplate.cs: `RdtIcoShop^s`, `RdtBtnShop.bflyt`, `PatchAppletIcon`), themezernx.github.io/LayoutDocs.
- TooTallNate/switch-nsp-forwarder, ITotalJustice/sphaira (owo.cpp — forwarder builder, deterministic tid).
- Локально: docs/HOMEBREW.md, vendor/autorun-forwarder/, src/app/retro_forwarder.hpp, src/install/ (InstallBackend, nsext, es).

## Статус консоли на момент отчёта
Висит фатальный экран `2210-1024` (Program 0100000000001042) после теста eShop-кнопки. Требуется физическое нажатие POWER для перезагрузки. pipensx не запущен, данных не потеряно.
