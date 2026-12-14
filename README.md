# Turtle Audio Hub Light (`TAH_Light`)

**Надлегка нативна Windows-утиліта на чистому C++ (Win32 API) для гарнітури Turtle Beach Stealth 600 Gen 2 USB**  
*Ultra-lightweight pure native C++17 (Win32 API) Windows utility for Turtle Beach Stealth 600 Gen 2 USB*

---

## Особливості `TAH_Light`

- **Один автономний `.exe` (~393 КБ)** — без Python, без WebView2, без сторонніх DLL (лише вбудовані системні DLL Windows).
- **1 процес, ~0% CPU, < 5 МБ RAM** (рівень HWiNFO64: ~0.8–4 МБ робочого набору / Private Bytes).
- **Повний функціональний паритет із v1.1.0**:
  - **Прямий протокол Airoha RACE (AB1565) over USB HID** (`hid.dll` + `setupapi.dll`, `VID 0x10F5`, `PID 0x004C / 0x004B / 0x0049`, `UsagePage 0xFF13`, `Output Report 0x06`, `Input Report 0x07`, 62 байти). Команда `0x0CCE` та EQ-індекс `0` суворо заблоковані.
  - **Нативний WinRT/COM Xbox GIP-анлокер** (`Windows.Gaming.Input.Custom`, `{C91E76C0-1C6E-450B-8B33-5DB3947F6416}`, `SendMessage(0, 0x1B, [01 02 03 04 09])`) для автоматичного перемикання донгла `0x004C` у режим HID `0xFF13`.
  - **Системний трей (`Shell_NotifyIconW`)** із динамічним GDI-рендером відсотка батареї, нативними сповіщеннями (`<=20%`, `<=10%`) та швидким меню (Відкрити/Сховати, EQ 1–4, Оновити, Перезапустити донгл, Вихід).
  - **Компактне системне Win32-вікно (`comctl32.dll`)**: статус гарнітури, заряд, прошивка донгла/гарнітури, слайдери **Mic Monitor (`0..31`)** та **Tones (`0..15`)**, вибір **EQ (`1..4`)**, чекбокси **Автозапуск із Windows** і **Детектор кліпінгу мікрофона**, кнопки **Перезапустити донгл** та **Вимкнути енергозбереження USB (фікс Windows)**.
  - **Детектор кліпінгу мікрофона (`winmm.dll`)**: Shared Mode (`48000 / 16000 Hz`, 16-bit mono), поріг `>= 1.6 с` при `RMS > -12 dBFS` і `>= 1.0%` семплів `|sample| >= 31100`, cooldown `45 с`, автоматична пауза (закриття `waveIn`) при Offline і перепідключення через `4 с` після USB-ресету.
  - **USB-інструменти (`cfgmgr32.dll`, `pnputil.exe`, `powercfg.exe`)**: перезапуск строго батьківського композитного вузла `USB\VID_10F5&PID_004C|004B\<id>` та вимкнення USB Selective Suspend + енергозбереження реєстру `VID_10F5` через UAC (`runas`) лише за кліком користувача, без `powershell.exe`.
  - **Single Instance (Named Mutex)**, згортання у трей при закритті вікна, збереження налаштувань у `%LOCALAPPDATA%\TurtleAudioHub\tah_light.ini`.

## Збірка з вихідного коду

Потрібен MinGW-w64 (наприклад WinLibs POSIX UCRT: `winget install BrechtSanders.WinLibs.POSIX.UCRT`):

```bat
build.bat
```

Готовий автономний файл `TAH_Light.exe` створюється в корені репозиторію.

## Тестування

- **Юніт-тести C++ (протокол, безпека `0x0CCE`, EQ `1..4`, DSP кліпінгу, USB-селектор, трей):**
  ```powershell
  g++ -std=c++17 -O2 -Wall -Wextra -finput-charset=UTF-8 -DUNICODE -D_UNICODE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00 -static tests\test_tah_light.cpp src\config.cpp src\gip_unlocker.cpp src\hid_client.cpp src\mic_monitor.cpp src\tray.cpp src\usb_tools.cpp -o build_light\test_tah_light.exe -lcomctl32 -lshell32 -ladvapi32 -lole32 -lhid -lsetupapi -lwinmm -lcfgmgr32 -lpsapi -lgdi32 -luser32
  .\build_light\test_tah_light.exe
  ```
- **Живий самотест із таймаутом (записує звіт у `%LOCALAPPDATA%\TurtleAudioHub\selftest_light.json`):**
  ```powershell
  .\TAH_Light.exe --self-test 12
  ```

## Ліцензія

[MIT License](LICENSE)
