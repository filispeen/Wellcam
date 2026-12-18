# PLAN.md — Wellcam Roadmap

Актуальний план розвитку **Wellcam** (Android Server + Windows 11 Client `Wellcam Connect`).
Робота ведеться поетапно, з перевіркою кожного етапу локально (збірка + тести + живий тест на пристрої) перед переходом до наступного.

**Архітектурне рішення по стеках:**
- **Android Server (`Server/`)** — залишається на **Kotlin + Jetpack Compose** (`Camera2`, апаратний `MediaCodec` через `Surface`, `UsbManager`/AOA, `NsdManager`). Переписувати сервер на Rust не планується.
- **Windows Client (`Client/`)** — поточний C++17 CLI (`wellcam_connect.exe`) використовується як робочий CLI та референсна реалізація пайплайну; десктопний GUI (Етап 4) планується реалізувати на **Rust + `gpui-kit`** як єдиний бінарник (GUI за замовчуванням + `--cli` режим).

---

## Етап 1 — Швидкі фікси та стабілізація бази

**Ціль:** прибрати дрібний техборг, зафіксувати документацію проєкту та закрити базовим тестовим покриттям чисту логіку протоколу й контролера.

- [x] `AGENTS.md` — інструкція архітектури, інваріантів Protocol v2 / AOA / `WCMD` і правил розробки.
- [x] `PLAN.md` — узгоджений поетапний план робіт.
- [x] Кореневий `README.md` — загальний огляд проєкту, вимоги, швидкий старт (Server + Client) і посилання на специфікації.
- [x] `Client/bridge/FrameBridge.h` + `Client/patches/vcam-bridge.patch` — вимкнути безумовне логування `TraceEnabled() = true` у `VCamSampleSource`; зробити трасування opt-in через файл-маркер `C:\ProgramData\WellcamBridge.trace` (працює в Session 0 / `FrameServer`).
- [x] `Client/src/control.cpp` — виводити список доступних `resolutions` у команді `show` (узгоджено з повідомленням `Unknown resolution. Type show for the list on the phone.`).
- [x] `Client/install.ps1` — виправити застарілу підказку (`VCamSample.exe` → `wellcam_connect.exe`).
- [x] Unit-тести:
  - `Client/tests/protocol_control_test.cpp` (CTest target `wellcam_tests`) — `StreamParser`, `BuildCommand`, `Controller`.
  - `Server/app/src/test/java/com/filispeen/Wellcam/ProtocolAndCommandParserTest.kt` — `Protocol`, `CommandParser`, `EncoderSupport`.

---

## Етап 2 — Продуктивність і якість віртуальної камери

**Ціль:** зняти штучне обмеження 30 fps і прибрати подвійну CPU-конвертацію кольору між `wellcam_connect.exe` та `VCamSampleSource.dll`.

- [x] **Динамічний / 60 fps у `FrameBridge` та `VCamSampleSource`**:
  - Додати `fps` у `FrameBridge::Header` (`VCM3`, `Magic = 0x334D4356`).
  - Передавати актуальний FPS у `MF_MT_FRAME_RATE` та `SetSampleDuration(...)` замість захардкоджених `30` і `333333`.
- [x] **Оптимізація пайплайну BGRA → NV12**:
  - Передавати NV12 напряму через `FrameBridge` (`Client/src/renderer.cpp` + `VCamSampleSource`) замість подвійної конвертації `YUV → BGRA → скалярний NV12` на кожен `RequestSample`.
  - Зберегти сумісність із RGB32 media type (зворотна конвертація лише коли клієнтська програма явно обирає RGB32).
- [x] **Зниження зайвих копіювань / затримки**:
  - Додано opt-in профілювання `--profile` (`decode`, `render`, `bridge_write`, `bridge_age` за 5-секундне вікно) і таймстемпи публікації `VCM4` у `FrameBridge` (та періодичний `bridge_age` у `WellcamBridge.trace`).
  - Усунуто зайві копіювання: прямий запис NV12 у shared memory (`WriteNV12InPlace`), обхід `sws_scale` і проміжних буферів для сумісних NV12-кадрів, кешування `sws_setColorspaceDetails` і усунення зайвої алокації `_scratch` у `VCamSampleSource`.

---

## Етап 3 — Розширення керування та зручності підключення

**Ціль:** вирівняти можливості телефона й ПК-клієнта та спростити Wi-Fi підключення.

- [x] **Zoom через протокол і збереження налаштувань**:
  - Зберігати `zoom` у `SharedPreferences` (скидати при зміні камери).
  - Додати `zoom` і `maxZoom` у `stateJson()` (`ServerViewModel.kt`) та команду `zoom` у `WCMD` (`ServerViewModel.kt`, `Client/src/control.cpp`, `Server/docs/AOA_PROTOCOL.md`).
- [x] **Ліхтарик (`torch`)**:
  - Додати `hasTorch`/`setTorch` у `CameraBackend`/`Camera2Backend`, перемикач у `CameraTab`, поля `torch` у `stateJson()` та команду `torch on|off` у `WCMD` і `Client/src/control.cpp`.
- [x] **Автовиявлення по Wi-Fi (mDNS / NSD)**:
  - Публікація сервісу `_wellcam._tcp` з Android (`NsdAdvertiser` / `NsdManager`) під час роботи в режимі Wi-Fi.
  - Автоматичний пошук телефона на ПК (`--wifi` / `--tcp auto`, `Client/src/mdns_discover.cpp`) без ручного введення `--tcp <ip>:11203`.
- [x] **Авто-скидання `upstream/` у `Client/install.ps1`** перед повторним застосуванням оновленого `vcam-bridge.patch`.
- [ ] **Додаткові параметри камери (опційно на майбутнє)**:
  - Блокування автофокусу / ручний фокус, баланс білого, OIS/EIS стабілізація.

---

## Етап 4 — Десктопний клієнт Wellcam Connect на Rust + `gpui-kit`

**Ціль:** переписати ПК-клієнт у зручний Windows 11 застосунок на **Rust + `gpui-kit`** (єдиний бінарник: GUI за замовчуванням, CLI-режим за прапорцем `--cli`), зберігши повну сумісність із Protocol v2, AOA, `WCMD`, mDNS (`_wellcam._tcp`) та `FrameBridge` (`VCM3` NV12).

- [ ] **Ядро клієнта на Rust** (транспорти TCP/mDNS і USB AOA, парсер Protocol v2, `WCMD`-контролер, FFmpeg H.264/H.265 декодер із D3D11VA/CPU fallback, запис NV12 у `Global\CppVirtualCamera.Frame` (`VCM3`) і запуск `MFCreateVirtualCamera`).
- [ ] **Єдиний бінарник (`GUI` + `--cli`)**:
  - GUI за замовчуванням на `gpui-kit`: статус підключення (AOA / Wi-Fi mDNS / ручний IP), live-статистика (FPS, бітрейт, декодер GPU/CPU, пропущені байти).
  - Локальне вікно прев'ю (опційно вимикається для економії ресурсів).
  - Панель керування всіма параметрами `WCMD` (камера, роздільна здатність, FPS, кодек, бітрейт/CBR/VBR, витримка, ISO, zoom, torch, поворот).
  - Системний трей (згортання в трей, швидкий статус/вихід) та збереження налаштувань ПК-клієнта.
  - Повноцінний `--cli` режим для консольного запуску й скриптування.
- [ ] Дослідити запуск без ручного elevated-терміналу (Windows Service / broker для `Global\` shared memory або альтернативний механізм доступу для `FrameServer`).

---

## Етап 5 — Беклог

- [ ] **Рефакторинг Android Server UI**: розбити `Server/app/src/main/java/com/filispeen/Wellcam/CameraServerLandscape.kt` (~1200 рядків) на окремі модулі UI (`GeneralTab`, `CameraTab`, `PreviewPane`, спільні контролі).
- [ ] Передача звуку з мікрофона телефона (окремий аудіопотік у протоколі + віртуальний аудіопристрій або WASAPI bridge).
- [ ] Спрощення встановлення WinUSB / AOA-драйвера на Windows.