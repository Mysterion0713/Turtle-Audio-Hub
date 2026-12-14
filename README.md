# Turtle Audio Hub (TAH)

**Легка сучасна Windows-утиліта для бездротової гарнітури Turtle Beach Stealth 600 Gen 2 USB**  
*Lightweight modern Windows utility for the Turtle Beach Stealth 600 Gen 2 USB wireless headset*

---

## 🇺🇦 Українська

**Turtle Audio Hub (TAH)** — швидка та компактна заміна оригінального *Turtle Beach Audio Hub* для Windows 10/11, побудована на **Python + PyWebView (WebView2)** та прямому протоколі **Airoha RACE (AB1565) over USB HID**.

### Можливості
- **Моніторинг заряду батареї (`0–100%`)** у реальному часі та фонове опитування кожні 60 секунд.
- **Динамічна іконка в системному треї Windows** із чіткою цифрою заряду та кольоровою індикацією:
  - 🟢 Зелена (`> 50%`)
  - 🟡 Жовта (`21–50%`)
  - 🔴 Червона (`<= 20%`)
  - ⚪ Сіра (`--` при вимкненій гарнітурі або відсутності донгла)
- **Нативні сповіщення Windows (`Shell_NotifyIcon` через `pystray`)** при зниженні заряду до `<= 20%` та `<= 10%` — без запуску `powershell.exe` чи сторонніх дочірніх процесів (спрацьовують одноразово й скидаються лише після підзарядки вище порогу).
- **Керування аудіопараметрами гарнітури «по повітрю»**:
  - **Mic Monitor / Sidetone (`0–31`)** — рівень самопрослуховування мікрофона.
  - **Гучність сигналів / Tones (`0–15`)** — гучність звукових підказок гарнітури.
  - **EQ Preset (`1–4`)** — перемикання еквалайзера (`1: Signature Sound`, `2: Bass Boost`, `3: Bass + Treble`, `4: Vocal Boost`; службовий індекс `0` заблоковано).
- **Читання версій прошивок** USB-передавача (донгла) та самої гарнітури.
- **Автозапуск із Windows** в один клік (`HKCU\Software\Microsoft\Windows\CurrentVersion\Run`).
- **Профілактика та лікування бага мікрофона («кліпінг / 415 база» на `VID_10F5&PID_004C`)**:
  - **Фоновий детектор кліпінгу мікрофона** (тумблер в UI зі збереженням у `%LOCALAPPDATA%\TurtleAudioHub\config.json`): легке захоплення в Shared Mode (`48000 Hz` / `16000 Hz`, 16-bit mono) через нативний WinAPI `winmm.dll` (`waveIn*`) — не блокує мікрофон у Discord, Google Meet чи Telegram. Спрацьовує при безперервному кліпінгу `>= 1.6 с` (`RMS > -12 dBFS` і частка семплів `|sample| >= 31100` перевищує `1.0%`), надсилає нативне сповіщення з cooldown `45 с`, автоматично призупиняється при Offline гарнітури та перепідключається після USB-ресету.
  - **«Перезапустити донгл»** (кнопка в UI та пункт меню трею): знаходить строго батьківський композитний USB-вузол `USB\VID_10F5&PID_004C` / `PID_004B` (без `&MI_*` / `&IGA_*` / `HID\*`), виконує `pnputil /restart-device` із запитом UAC лише за натисканням користувача та підказує підняти/опустити штангу мікрофона.
  - **«Вимкнути енергозбереження USB (фікс Windows)»**: за кліком користувача (UAC) вимикає *USB Selective Suspend* (AC/DC) через `powercfg` і забороняє енергозбереження в реєстрі (`SelectiveSuspendEnabled = 0`, `EnhancedPowerManagementEnabled = 0`) для вузлів `VID_10F5`.
- **Автоматичне пробудження Xbox GIP донгла (`10F5:004C`)**: нативне перемикання передавача з режиму Xbox GIP (`dc1-controller.inf`) у режим `USB\COMPOSITE` (`HID 0xFF13`) через WinRT `Windows.Gaming.Input.Custom` (GIP-інтерфейс `{C91E76C0-1C6E-450B-8B33-5DB3947F6416}`, команда `0x1B`, payload `01 02 03 04 09`) без потреби запускати офіційний софт.
- **Безпечний HID-транспорт**: короткочасне відкриття пристрою лише на час транзакції з `threading.Lock()`, стійкість до сну Windows та гарячого перепідключення донгла. Кеш WebView2 ізольовано в `%LOCALAPPDATA%\TurtleAudioHub\webview2`.

### Підтримувані пристрої (USB HID)

| Пристрій | VID | PID | Usage Page | Usage | Recipient (`rcpt`) |
| :--- | :---: | :---: | :---: | :---: | :---: |
| Донгл Xbox / GIP | `0x10F5` | `0x004C` | `0xFF13` | `0x0001` | `0x80` (гарнітура) / `0x00` (донгл) |
| Донгл USB / PC | `0x10F5` | `0x004B` | `0xFF13` | `0x0001` | `0x80` (гарнітура) / `0x00` (донгл) |
| Гарнітура по USB-C | `0x10F5` | `0x0049` | `0xFF13` | `0x0001` | `0x00` (пряме підключення) |

### Протокол Airoha RACE over USB HID (AB1565)

- **Запис (Output Report `0x06`, 62 байти):**  
  `[0x06, len(race_bytes), recipient, *race_bytes, 0x00...]`
- **Таймінг:** пауза `200 мс` перед читанням відповіді.
- **Читання (Input Report `0x07`, 62 байти):**  
  Виконується виключно через `device.get_input_report(0x07, 62)`. Перші 3 байти — заголовок HID (`07 <race_len> <rcpt>`), далі йде буфер `race = report[3 : 3 + race_len]`, у якому відповідь шукається за сигнатурою фрейму `05 5D` або `05 5B`.

| Функція | Дія | RACE Payload (Hex) | Формат відповіді у `race` |
| :--- | :---: | :--- | :--- |
| **Заряд батареї** | Read | `05 5A 03 00 D6 0C 00` | `05 5D 05 00 D6 0C 00 00 <level>` (`0..100%`) |
| **Версія прошивки** | Read | `05 5A 03 00 07 1C 00` | `05 5D ... 07 1C ... <utf8_str>` (`rcpt=0x00` / `0x80`) |
| **Mic Monitor** | Read | `05 5A 04 00 01 09 21 00` | Байт `[9]` фрейму `05 5D ... 01 09` (`0..31`) |
| **Mic Monitor** | Write | `05 5A 05 00 00 09 21 00 <lvl>` | ACK фрейм `05 5D` / `05 5B` (`<lvl>` = `0..31`) |
| **Tones / Prompts** | Read | `05 5A 04 00 01 09 20 00` | Байт `[9]` фрейму `05 5D ... 01 09` (`0..15`) |
| **Tones / Prompts** | Write | `05 5A 05 00 00 09 20 00 <lvl>` | ACK фрейм `05 5D` / `05 5B` (`<lvl>` = `0..15`) |
| **EQ Preset** | Read | `05 5A 04 00 01 09 00 00` | Байт `[9]` фрейму `05 5D` / `05 5B` (`1..4`) |
| **EQ Preset** | Write | `05 5A 05 00 00 09 00 00 <idx>` | ACK фрейм `05 5D` / `05 5B` (`<idx>` = `1..4`, `0` заблоковано) |

> **Увага:** Команда `0x0CCE` та будь-які DFU/неперевірені команди суворо заблоковані, оскільки `0x0CCE` підвішує HID-ендпоінт пристрою.

### Встановлення та запуск

#### Варіант 1: Портативна версія (`--onedir`)
Завантажте `TurtleAudioHub_Portable.zip` зі сторінки **Releases**, розпакуйте папку `TurtleAudioHub` у зручне місце (поруч із `TurtleAudioHub.exe` лежить папка `_internal/` із залежностями — без щоразового розпакування у `%TEMP%`) та запустіть `TurtleAudioHub.exe`.

#### Варіант 2: Запуск із вихідного коду
```powershell
pip install -r requirements.txt
python main.py
```
Для запуску без консольного вікна двічі клікніть `run.bat` (використовує `pythonw.exe`).

#### Тести та збірка портативного `.exe`
```powershell
python -m unittest discover -s tests -v
```
```powershell
python -m PyInstaller --noconfirm --clean --onedir --noconsole --name TurtleAudioHub --icon "ui\app.ico" --add-data "ui;ui" --hidden-import hid --collect-binaries hid --hidden-import clr --collect-all pythonnet --collect-all clr_loader --hidden-import pystray._win32 main.py
```

---

## 🇬🇧 English

**Turtle Audio Hub (TAH)** is a fast, lightweight Windows 10/11 replacement for the official *Turtle Beach Audio Hub*, built with **Python + PyWebView (WebView2)** and direct **Airoha RACE (AB1565) over USB HID** communication.

### Key Features
- **Real-time Battery Level (`0–100%`)** with automatic 60-second background polling and manual refresh.
- **Dynamic System Tray Battery Icon** rendered with Pillow (64x64):
  - 🟢 Green (`> 50%`), 🟡 Yellow (`21–50%`), 🔴 Red (`<= 20%`), ⚪ Gray (`--` when Offline).
- **Native Windows Low-Battery Notifications (`pystray` / Win32 `Shell_NotifyIcon`)** at `<= 20%` and `<= 10%` without spawning `powershell.exe` or child processes (one-shot hysteresis; resets only when charged above threshold).
- **Over-the-Air Headset Controls** (200 ms slider debounce):
  - **Mic Monitor / Sidetone (`0–31`)**
  - **Tones / Prompts Volume (`0–15`)**
  - **EQ Presets (`1–4`)**: `1: Signature Sound`, `2: Bass Boost`, `3: Bass + Treble`, `4: Vocal Boost` (index `0` is invalid/reserved and blocked)
- **Dongle & Headset Firmware Version Readout**.
- **Start with Windows** toggle (`HKCU\Software\Microsoft\Windows\CurrentVersion\Run`).
- **Microphone Clipping Prevention & Recovery (`VID_10F5&PID_004C`)**:
  - **Background Microphone Clipping Detector** (persisted UI toggle in `%LOCALAPPDATA%\TurtleAudioHub\config.json`): lightweight Shared-Mode capture (`48000 Hz` / `16000 Hz`, 16-bit mono) via native WinAPI `winmm.dll` (`waveIn*`) without locking the mic for Discord, Google Meet, or Telegram. Triggers a native tray notification (45s cooldown) on continuous `>= 1.6s` clipping (`RMS > -12 dBFS` and `> 1.0%` samples with `|sample| >= 31100`), pauses automatically when the headset goes Offline, and reconnects cleanly after a USB dongle reset.
  - **Restart USB Dongle** (UI button & tray menu item): strictly targets the parent composite USB node `USB\VID_10F5&PID_004C` / `PID_004B` (excluding `&MI_*`, `&IGA_*`, and `HID\*`), restarts it via `pnputil /restart-device` (UAC prompted only on click), and automatically resumes HID polling.
  - **Disable USB Power Saving (Windows Fix)**: on explicit click (UAC), disables USB Selective Suspend (AC/DC) via `powercfg` and clears `SelectiveSuspendEnabled` / `EnhancedPowerManagementEnabled` for `VID_10F5` registry nodes.
- **Automatic Xbox GIP Dongle Wakeup (`10F5:004C`)**: natively switches the Xbox transmitter from Xbox GIP (`dc1-controller.inf`) into `USB\COMPOSITE` (`HID 0xFF13`) via WinRT `Windows.Gaming.Input.Custom` (`{C91E76C0-1C6E-450B-8B33-5DB3947F6416}`, command `0x1B`, payload `01 02 03 04 09`) after hot-plugging or PC reboot without running official software.
- **Resilient Thread-Safe HID Layer**: short-lived per-transaction HID handles guarded by `threading.Lock()` and `try/finally`, surviving Windows sleep/wake cycles and dongle hot-plugging. WebView2 storage is isolated in `%LOCALAPPDATA%\TurtleAudioHub\webview2`.

### Supported USB HID Targets (`VID 0x10F5`, `Usage Page 0xFF13`, `Usage 0x0001`)
- `PID 0x004C` — Xbox / GIP Wireless Transmitter (`recipient = 0x80` headset, `0x00` dongle)
- `PID 0x004B` — USB / PC Wireless Transmitter (`recipient = 0x80` headset, `0x00` dongle)
- `PID 0x0049` — Headset via direct USB-C cable (`recipient = 0x00`)

### Portable Release (`--onedir`)
Download `TurtleAudioHub_Portable.zip` from **Releases**, extract the `TurtleAudioHub/` directory (keeps `TurtleAudioHub.exe` alongside `_internal/` with no `%TEMP%` self-extraction), and run `TurtleAudioHub.exe`.

### Running from Source
1. Install dependencies (uses **`hidapi`**, not `hid`, so native `hidapi` binaries are bundled cleanly):
   ```powershell
   pip install -r requirements.txt
   ```
2. Launch:
   ```powershell
   python main.py
   ```
   Or double-click `run.bat` to launch windowless via `pythonw.exe`.

### Tests & Portable Build
```powershell
python -m unittest discover -s tests -v
```
```powershell
python -m PyInstaller --noconfirm --clean --onedir --noconsole --name TurtleAudioHub --icon "ui\app.ico" --add-data "ui;ui" --hidden-import hid --collect-binaries hid --hidden-import clr --collect-all pythonnet --collect-all clr_loader --hidden-import pystray._win32 main.py
```

### License
Released under the [MIT License](LICENSE).
