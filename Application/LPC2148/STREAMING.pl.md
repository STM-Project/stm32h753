# Panel termometrów LPC na STM32H753

`/nowa` wyświetla trzy termometry, wykres oraz stany wejść i wyjść. Panel
pobiera bieżące wartości z `/api/nowa` i używa nazw oraz progów ustawionych
w H7. Oryginalne pola wejść i przyciski pozostają w widoku, a firmware
zgłasza brak podłączenia wejść i wyłącza przyciski.

Rozpakuj `sdcard.zip` do głównego katalogu karty, aby plik trafił do
`LPC/NOWA.HTM`. Wygeneruj archiwum po zmianie zasobów poleceniem
`python3 Application/LPC2148/generate_assets.py`. Opcja `--check`
sprawdza zgodność archiwum z wersją źródłową.

Serwer odczytuje plik porcjami. Każdy odczyt zajmuje mutex SD tylko
na czas operacji FatFs. Grafika i biblioteki są osadzone w dokumencie.
