# RAM podczas OTA - panel HTTPS wylaczony

## Zakres

`CONFIG_LED_CONTROLLER_WEB_DIAGNOSTICS=n` wylacza serwer HTTPS na porcie 443,
mDNS `sterownik-led.local`, certyfikat serwera i bufor ostatnich logow WWW.
Nie wylacza klienta HTTPS pobierajacego OTA z GitHub, automatycznego OTA,
komend OTA przez MQTT ani lokalnego hotspotu OTA z LCD. Numer firmware,
format rekordu AT24C08N, haslo panelu, GPIO i sterowanie lokalne pozostaja
bez zmian. Haslo panelu jest zachowane w rekordzie; po ponownym wlaczeniu
funkcji nie trzeba go ustawic od nowa.

Panel mozna przywrocic przez `CONFIG_LED_CONTROLLER_WEB_DIAGNOSTICS=y`
w `sdkconfig.esp32doit-devkit-v1` i ponowny build. Nalezy to zrobic tylko
po analizie pamieci na urzadzeniu; sama zmiana konfiguracji nie jest OTA.

## Diagnostyka bez WWW

Konsola UART: `diag status`, `diag ota`, `diag hardware`, `diag stacks` lub
`diag all`. Ostatnie polecenie czysci ekran tylko po `term vt100`, wtedy
rowniez naglowki uzywaja kolorow VT100. `diag watch` pokazuje staly ekran
z odswiezaniem zmian, tylko w trybie VT100. Szczegoly: [UART_TERMINAL.md](UART_TERMINAL.md).
Komendy wypisuja migawki na zadanie i nie przerywaja wpisywania polecen.
`logs on` wlacza surowe ESP_LOG na UART, `logs off` przywraca spokojna konsole.
Samo podlaczenie terminala nie jest wykrywane przez TX/RX/GND. Bez linii
sterujacej DTR/RTS logi nie wlaczaja sie automatycznie; po kazdym restarcie
REPL zaczyna z logami UART wylaczonymi.
Nie jest to bufor historycznych logow; po wylaczeniu panelu ostatnie wpisy
WWW nie sa juz przechowywane. Statusy pozostaja dostepne przez `wifi status`,
`mqtt status`, `settings status`, `ina status` i `temp status`.

HA: istniejaca encja diagnostyczna OTA odczytuje retained temat
`sterownik-led/<device_id>/ota/status`. Atrybuty zawieraja stan, etap,
blad, HTTP, TLS, `free_heap`, `largest_block`, `min_free_heap`, pomiary
`failure_free_heap` i `failure_largest_block` sprzed zwolnienia nieudanej
sesji oraz wynik/termin automatycznego sprawdzania GitHub. Zera w polach
`failure_*` oznaczaja brak takiej migawki, nie dowod, ze pamieci wystarczalo.
Nie publikujemy pelnego strumienia ESP_LOG stale do HA: wymagaloby to bufora
lub duzego ruchu MQTT w chwili, gdy pamiec jest najbardziej obciazona.

`min_free_heap` to minimum wewnetrznego 8-bit heap od startu systemu.
Nie okresla wielkosci najwiekszego ciaglego bloku. `free_heap` i
`largest_block` sa migawkami z etapu OTA lub po bledzie; wynik po
sprzatnieciu TLS moze byc wyzszy od wyniku tuz przed abortem.

## Weryfikacja na ESP32 - nie wykonana

1. Po uzgodnionym wgraniu sprawdzic `diag status`: wersje, wolny heap,
   najwiekszy blok, minimum oraz Discovery/SUBACK/PUBACK. Zachowac wynik.
2. Sprawdzic `diag hardware` z LCD i bez LCD; brak DS1307 porownac z etapem
   `probe_0x68`, `pointer_0x08`, `read_byte_0x08` lub `read_records`.
   Wykonac pomiar VCC, SDA i SCL przed uznaniem DS1307 za uszkodzony.
3. Sprawdzic `diag ota` oraz atrybuty encji OTA w HA przed i po automatycznej
   probie. Brak `auto_error` nie potwierdza udanej instalacji obrazu.
4. Dopiero za zgoda uzytkownika wykonac kontrolowana aktualizacje OTA.
   Zapisac etap bledu, `min_free_heap`, `failure_*`, `http_status`,
   `tls_error` i minimum stosu zadania OTA. Sprawdzic lokalne przyciski,
   PIR, pilot, LCD i MQTT w trakcie oraz po powrocie.
5. Sprawdzic przypisanie KEY1 w HA: nowa wartosc domyslna to kanaly 1+2,
   ale istniejacy rekord DS1307 zachowuje dotychczasowe przypisanie.

Zgloszenie uzytkownika o braku RAM podczas poprzedniej proby OTA jest
wiarygodnym wynikiem z urzadzenia. Surowe wartosci z tamtego komputera
nie sa dostepne w repo, wiec nie da sie z nich wyliczyc szczytowego zuzycia.
Build mierzy tylko statyczne RAM i rozmiar obrazu, nie wolny heap podczas
TLS ani stan fizycznej magistrali I2C.

## Wyniki kompilacji

Ten sam kod, `esp32doit-devkit-v1`, ESP-IDF 6.0.1, debug:

| Panel HTTPS | Statyczny RAM | Flash |
| --- | ---: | ---: |
| wlaczony | 122760 B | 1408769 B |
| wylaczony | 96632 B | 1308977 B |

Roznica: 26128 B statycznego RAM i 99792 B flash mniej bez panelu.
Po dalszej, drobnej optymalizacji logowania finalny build z panelem OFF
ma 96636 B statycznego RAM i 1309009 B flash. Nie jest to juz dokladnie
ten sam kod co w dwuwariantowym porownaniu powyzej.
Podczas pracy oszczedzane sa ponadto zasoby zadania HTTP(S) i sesji TLS;
ich wielkosci nie da sie uczciwie podac jako zmierzonej roznicy wolnego
heap bez uruchomienia obu obrazow na tej samej plytce. Zadanie startowe
WWW mialo skonfigurowany stos 16 KiB, a zadanie serwera HTTPS 12 KiB.
Bufor logow WWW o pojemnosci 48 x 256 znakow takze zostal usuniety z
obrazu. Te skladniki nie sa dodatkowymi 26 KiB do sumowania: czesc jest
juz w podanej statycznej roznicy.
