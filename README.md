# Unbox

Минималистичное приложение: вставьте ссылку или перетащите файл — Unbox скачает и распакует.
C++17 + WebView (интерфейс на HTML, ядро на C++). Форматы: zip (в т.ч. zip64), tar, tar.gz/tgz, gz.

- Файлы попадают в `Downloads/Unbox/<имя архива>/`
- Перетаскивание: файл с диска, ссылка из браузера, вставка ссылки (Ctrl+V)
- Защита от zip-slip, проверка CRC32, при ошибке недораспакованная папка удаляется
- Тёмная/светлая тема по системе

## Сборка
**Windows** (нужны CMake и Visual Studio Build Tools, либо MinGW-w64; WebView2 Runtime есть в Windows 10/11):

    build.bat

**Linux:** `sudo apt install libwebkit2gtk-4.1-dev libgtk-3-dev curl`, затем
`cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build --target Unbox`

**macOS:** `cmake -B build && cmake --build build --target Unbox`

Если нет Windows-машины: залейте папку в GitHub — `.github/workflows/build.yml` соберёт `Unbox.exe`.

## Структура
    src/core.hpp   загрузка + распаковка (WinHTTP на Windows, curl на Linux/macOS, zlib)
    src/main.cpp   окно WebView и связка с интерфейсом
    res/ui.html    весь интерфейс; res/icon.svg|ico — иконка
    test/          тест ядра и заглушка webview для проверки без GUI
