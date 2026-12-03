# Konsola UART: tryb tekstowy i VT100

Konsola UART0 startuje w trybie `plain`, z `logs off`. Nie wysyla kolorow
ani nie czysci ekranu. To pozwala bez zaklocen wpisywac polecenia przez
PlatformIO i proste terminale. MQTT i lokalne sterowanie dzialaja niezaleznie.

| Polecenie | Dzialanie |
| --- | --- |
| `term status` | Pokazuje tryb terminala i stan logow UART. |
| `term vt100` | Wlacza edycje linii ANSI i kolory ESP_LOG na UART. |
| `term plain` | Wraca do prostego ASCII bez kolorow. |
| `term probe` | Pyta aktywny terminal o obsluge ANSI; timeout ok. 0,5 s. |
| `logs on` / `logs off` | Wlacza/wylacza ESP_LOG na UART, bez zmiany MQTT. |
| `diag all` | Jednorazowa migawka; czysci ekran tylko w trybie VT100. |
| `diag watch` | Staly ekran VT100 z aktualizacjami raz na sekunde. |

`diag watch` grupuje stany LED i PIR, Wi-Fi/MQTT/OTA oraz pomiary i sprzet.
Kolory wyrozniaja stany kanalow, PIR i sieci oraz bledy OTA. Wymaga terminala
VT100 o co najmniej 80 kolumnach i 24 wierszach. Pokazuje rowniez INA228,
DS18B20, OTA, heap oraz diagnostyke I2C/LCD/DS1307. Wiersze bez zmian nie sa
drukowane ponownie. Ekran miesci sie w 80 kolumnach. Podczas tego widoku
surowe logi UART sa wstrzymane;
ich poprzednie ustawienie wraca po wyjsciu. Klawisz `q`, `Esc` lub `Ctrl-C`
wychodzi bez Enter. Po 30 minutach widok sam wraca do konsoli, co ogranicza
skutki utraty terminala. Komendy `diag status/ota/hardware/stacks` pozostaja
prostymi migawkami.

Nie ma wiarygodnej flagi podlaczenia terminala dla trzech przewodow
TX/RX/GND. Probe sprawdza jedynie odpowiedz aktualnego programu terminalowego,
nie fizyczne polaczenie. Bootloader i wczesne logi ROM nie podlegaja tym
ustawieniom. Po restarcie powraca tryb `plain` i `logs off`.

## Test na ESP32 - nie wykonany

1. W PlatformIO wykonac `term status`, `diag all`: bez `ESC` i kolorow.
2. W PuTTY wykonac `term probe`; potwierdzic `VT100`. W razie braku
   odpowiedzi ustawic `term vt100` recznie.
3. Wykonac `logs on`, sprawdzic kolory I/W/E oraz powrot po `logs off`.
4. Wykonac `diag watch`, zmienic jasnosc przyciskiem, sprawdzic aktualizacje
   wiersza LED i lokalne sterowanie; wyjsc `q`.
5. Podczas aktywnego widoku rozlaczyc terminal i sprawdzic powrot po
   30 minutach; nastepnie zmierzyc `diag stacks` oraz heap przed i po.
6. Wykonac `term plain` i sprawdzic, ze dalsze logi nie zawieraja ANSI.

Numer zrodel: 0.11.0. To nie jest wydanie OTA; zrodla mozna wypchnac bez
taga. Nie uruchamiac profilu Upload OTA bez zgody.
