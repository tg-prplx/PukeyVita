![PukeyVita](docs/banner.png)

# PukeyVita

Движок совместимости для одной игры, [PUKEY GODDESS SHOT TRICK](https://store.steampowered.com/app/4150720) (на титуле — Drunken Goddess Reflux, Unreal Engine 5), под PS Vita и Windows. Он читает файлы вашей купленной копии, исполняет её Blueprint, рисует интерфейс и бар, проигрывает видео и звук.

*An engine that runs your own copy of PUKEY GODDESS SHOT TRICK (Steam, version 1.0.2) on PS Vita and Windows. No game files are included. The guide is in Russian; the commands below work as they are.*

**Игры здесь нет.** В репозитории и в VPK нет ни ресурсов, ни кода игры. Нужна своя копия из Steam. Проект не связан с авторами игры.

## Что нужно

- Игра из Steam, версия 1.0.2 (сборка 27430232). Другие версии не поддерживаются: файлы проверяются по хешам.
- Компьютер с Windows 10 или 11, x64.
- [Visual Studio](https://visualstudio.microsoft.com/ru/downloads/) с компонентом «Разработка классических приложений на C++». CMake и Ninja входят в него.
- [Python](https://www.python.org/downloads/) 3.10 или новее.
- [ffmpeg](https://www.gyan.dev/ffmpeg/builds/). Проще всего `winget install Gyan.FFmpeg`.
- Для консоли: PS Vita, подготовленная для homebrew, около 1,5 ГБ на карте памяти и [VitaSDK](https://vitasdk.org/). Его кладут в `.sdk\vitasdk` или указывают в переменной `VITASDK`.

## Windows

Из корня репозитория, в PowerShell:

~~~powershell
.\tools\build.cmd pc
powershell -ExecutionPolicy Bypass -File tools\prepare.ps1 -Target pc
.\build\pc\PukeyVita.exe
~~~

Первая команда собирает программу и прогоняет тесты. Вторая находит игру в библиотеках Steam и готовит описание типов и звуки. Каталог Steam при этом только читается.

Если игра не нашлась, укажите её папку: `-Game "D:\Steam\steamapps\common\PUKEY_GODDESS_SHOT_TRICK"`. Программе тогда нужен путь к Paks первым аргументом:

~~~powershell
.\build\pc\PukeyVita.exe "D:\Steam\steamapps\common\PUKEY_GODDESS_SHOT_TRICK\PUKEY_GODDESS_SHOT_TRICK\Content\Paks"
~~~

| Клавиша | Действие |
|---|---|
| Стрелки или WASD | выбор, в поиске — ходьба |
| Мышь | выбор и нажатие, в поиске — взгляд |
| Enter или пробел | принять |
| Tab или Backspace | назад |
| Esc | назад или меню паузы |
| Q, E | вкладки; E в поиске — взаимодействие |
| V, H | View Status, View Hand |
| F | пропуск |
| F11 или Alt + Enter | весь экран |

Работает и геймпад с поддержкой XInput, кнопки как на Vita. Сохранение `save.bin` лежит рядом с программой.

## PS Vita

1. Соберите обе версии. Версия для ПК нужна для подготовки данных.

   ~~~powershell
   .\tools\build.cmd pc
   .\tools\build.cmd vita
   ~~~

2. Подготовьте данные. Видео перекодируется под декодер консоли, поэтому это занимает несколько минут.

   ~~~powershell
   powershell -ExecutionPolicy Bypass -File tools\prepare.ps1 -Target vita
   ~~~

3. Установите `build\vita\PukeyVita.vpk` через VitaShell. ID приложения — PKVT00001.
4. Скопируйте содержимое `build\vita_deploy\ux0` в `ux0:` на карте памяти. Должно получиться так:

   ~~~text
   ux0:data/PukeyVita/
     Paks/        пять файлов игры
     audio/       звуки
     video/       ролики
     cache/       готовые картинки, ускоряют загрузку
     schema.txt   описание типов
   ~~~

5. Запустите. Первая проверка файлов долгая, потом она пропускается.

При обновлении достаточно поставить новый VPK поверх старого: данные и сохранение останутся.

| Кнопка | Действие |
|---|---|
| Крестовина | выбор |
| Крест, круг | принять, назад |
| Левый и правый стик | ходьба и взгляд в поиске |
| Квадрат, треугольник | View Status, View Hand |
| L, R | вкладки |
| START | меню паузы |
| SELECT | пропуск |
| Касание | нажатие; в поиске движение пальцем поворачивает взгляд |
| L + R + SELECT | счётчик кадров |
| START + SELECT | выход |

Сохранение лежит в `ux0:data/PukeyVita/save.bin`, настройки рядом, в `settings.bin`.

## Если что-то не работает

| Что видно | Что делать |
|---|---|
| `prepare.ps1`: game is not found | Передать папку игры в `-Game` |
| `prepare.ps1`: ffmpeg is not found | Поставить ffmpeg и открыть новое окно PowerShell |
| «SCHEMA.TXT NOT FOUND» | Запустить `prepare.ps1`. На консоли проверить `ux0:data/PukeyVita/schema.txt` |
| «WRONG GAME VERSION», «READ ERROR» | Обновить игру до 1.0.2 или проверить целостность файлов в Steam, затем скопировать Paks заново |
| «GAME FILES NOT FOUND» | На ПК передать путь к Paks первым аргументом, на консоли проверить `ux0:data/PukeyVita/Paks` |
| Нет звука | На ПК нужна папка `build\vita_audio`, на консоли — `audio` |
| На консоли нет роликов | Проверить папку `video` |
| Долгие загрузки на консоли | Проверить папку `cache` |
| Зависание или вылет на консоли | Приложить к сообщению об ошибке журналы `*.log` из `ux0:data/PukeyVita` |

Файлы `cpu.txt`, `gxmsafe.txt` и `trace.txt` в папке данных включают диагностику и сильно замедляют игру. Для обычной игры их быть не должно.

## Что готово

Партии, карты, души, поиск, сохранения, магазин, настройки, титры и режим испытаний. Автоматические прогоны на ПК доходят до финала, выигрыш партий в них включён ключом.

Известные отличия от оригинала:

- нет достижений Steam и статистики;
- свет в комнате подобран по снимкам, а не рассчитан движком UE;
- часть мелких рисунков (жидкость и пузыри табло, глаза черепа) повторена на глаз: их цвет задан шейдерами движка UE.

Скорость на консоли — 55–60 кадров в секунду вне загрузок. Первый вход в бар занимал около 30 секунд; с тех пор загрузка ускорена, новых замеров на консоли пока нет.

## Для разработчиков

Устройство движка, тесты и инструменты описаны в [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md), разбор форматов — в [docs/RESEARCH.md](docs/RESEARCH.md), решения с причинами — в [docs/DECISIONS.md](docs/DECISIONS.md).

Иконку, картинки LiveArea и баннер рисует `tools/art.py`. Ему нужны Microsoft Edge или Chrome и ffmpeg.

Не присылайте в репозиторий файлы игры, снимки с её артом, SDK Sony и компилятор шейдеров.

## Лицензия

[GPL-3.0 или новее](LICENSE): этого требует распаковщик Kraken из gooz. Сторонний код перечислен в [THIRD_PARTY.md](THIRD_PARTY.md). Права на игру принадлежат её авторам.
