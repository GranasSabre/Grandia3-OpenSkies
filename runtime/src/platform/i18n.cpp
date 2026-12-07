// Language (setting "language", English by default): the game's own text stays English unless lang\<code>.tsv
// and its companions translate it (text_hook.cpp, sys_text.cpp, gs_texrep.cpp); the port's interface is
// German with "de" and English otherwise. The interface texts are written in German in the code;
// tr() returns their English version.
#include "platform.h"
#include <windows.h>
#include <string>
#include <unordered_map>
#include <vector>

namespace platform {

static const wchar_t* const TEXTS[][2] = {
    // in-game menu (overlay.cpp)
    {L"Einstellungen", L"Settings"},
    {L"An", L"On"},
    {L"Aus", L"Off"},
    {L"Grafik", L"Graphics"},
    {L"Bild", L"Picture"},
    {L"Spielablauf", L"Gameplay"},
    {L"Sprache und Text", L"Language and text"},
    {L"Menüs/Texte im 4:3-Format", L"Menus/text in 4:3 format"},
    {L"Große Dialogfenster", L"Large dialogue windows"},
    {L"Untertitel in Zwischensequenzen", L"Subtitles in cutscenes"},
    {L"Kämpfe bei Gegnerkontakt", L"Battles on monster contact"},
    {L"EXP aus Kämpfen", L"EXP from battles"},
    {L"Gold aus Kämpfen", L"Gold from battles"},
    {L"Kamera-Drehtempo", L"Camera turn speed"},
    {L"Undub: japanische Stimmen (ab Neustart)", L"Undub: Japanese voices (after a restart)"},
    {L"Undub aus", L"Undub off"},
    {L"Nach Kartenwechsel automatisch (Slot Auto)", L"Automatically after a map change (slot Auto)"},
    {L"Größe dieses Menüs", L"Size of this menu"},
    // update window (updater.cpp)
    {L"Beim Start nach Updates suchen", L"Check for updates at start"},
    {L"Update", L"Update"},
    {L"Neue Version verfügbar", L"New version available"},
    {L"Update installiert", L"Update installed"},
    {L"Update fehlgeschlagen", L"Update failed"},
    {L"installiert: ", L"installed: "},
    {L"Eine neue Version von Grandia III: Open Skies ist erschienen.", L"A new version of Grandia III: Open Skies is out."},
    {L"Alle Änderungen auf GitHub ansehen  ›", L"See all changes on GitHub  ›"},
    {L"Jetzt aktualisieren", L"Update now"},
    {L"Suche nach Updates …", L"Checking for updates …"},
    {L"Alles aktuell", L"Up to date"},
    {L"Keine Verbindung zu GitHub", L"No connection to GitHub"},
    {L"Einen Moment, GitHub wird gefragt, ob es eine neue Version gibt.", L"One moment, asking GitHub whether there is a new version."},
    {L"Du hast die neueste Version von Grandia III: Open Skies. Viel Spaß beim Spielen!", L"You have the newest version of Grandia III: Open Skies. Have fun playing!"},
    {L"GitHub ist gerade nicht erreichbar (keine Internetverbindung?). Das Spiel startet ohne Update-Prüfung.", L"GitHub can't be reached right now (no internet connection?). The game starts without the update check."},
    {L"Spielen", L"Play"},
    {L"Ohne Klick starten, wenn alles aktuell ist", L"Start without a click when up to date"},
    {L"Später", L"Later"},
    {L"Diese Version überspringen", L"Skip this version"},
    {L"Wird heruntergeladen …", L"Downloading …"},
    {L"Wird installiert …", L"Installing …"},
    {L"Fertig! Das Spiel startet neu …", L"Done! The game restarts …"},
    {L"Abbrechen", L"Cancel"},
    {L"Download-Seite öffnen", L"Open the download page"},
    {L"Ohne Update weiterspielen", L"Play without updating"},
    {L"Download fehlgeschlagen. Bitte die Internetverbindung prüfen.", L"Download failed. Please check the internet connection."},
    {L"Die heruntergeladene Datei ist beschädigt (Prüfsumme stimmt nicht).", L"The downloaded file is damaged (checksum mismatch)."},
    {L"Das Update-Archiv ist beschädigt: ", L"The update archive is damaged: "},
    {L"Keine Schreibrechte im Spielordner. Bitte das Update von Hand entpacken oder den Spielordner an einen anderen Ort verschieben (nicht unter \"Programme\").", L"No write access to the game folder. Please unzip the update by hand or move the game folder elsewhere (not under \"Program Files\")."},
    {L"Eine Datei des Spiels ist gesperrt oder schreibgeschützt: ", L"A game file is locked or read-only: "},
    {L"Schreiben fehlgeschlagen (voller Datenträger?): ", L"Writing failed (disk full?): "},
    {L"Das Update ist installiert. Bitte das Spiel neu starten.", L"The update is installed. Please start the game again."},
    {L"Soll Grandia III: Open Skies beim Start nach Updates suchen?\n\nDabei wird nur GitHub gefragt, ob es eine neue Version gibt; es werden keine Daten über dich gesendet. Du kannst das jederzeit im F1-Menü ändern.", L"Should Grandia III: Open Skies check for updates at start?\n\nIt only asks GitHub whether a new version exists; no data about you is sent. You can change this any time in the F1 menu."},
    {L"wird beim Kartenwechsel automatisch beschrieben; zum Speichern einen anderen Slot wählen", L"is written automatically after a map change; choose another slot to save"},
    {L"Kein Abbild der japanischen Disc 1 gewählt.", L"No image of the Japanese disc 1 chosen."},
    {L"Undub: Abbild von Grandia III (Japan) Disc 1 wählen (ISO)", L"Undub: choose the image of Grandia III (Japan) disc 1 (ISO)"},
    {L"Das gewählte Abbild ist nicht Grandia III (Japan) Disc 1.", L"The chosen image is not Grandia III (Japan) disc 1."},
    {L"braucht Widescreen", L"needs widescreen"},
    {L"Auto (an: Steam Deck)", L"Auto (on: Steam Deck)"},
    {L"Auto (aus)", L"Auto (off)"},
    {L"Kinobalken entfernen (experimentell)", L"Remove cinema bars (experimental)"},
    {L"Unschärfe (experimentell)", L"Blur intensity (experimental)"},
    {L"HD-Texturen", L"HD textures"},
    {L"Scharfe Schrift", L"Sharp text"},
    {L"60 fps (experimentell)", L"60 fps (experimental)"},
    {L"60 fps auch in Kämpfen (experimentell)", L"60 fps in battles too (experimental)"},
    {L"Zwischensequenzen mit START überspringen", L"Skip cutscenes with START"},
    {L"Filme mit START überspringen", L"Skip movies with START"},
    {L"Nachschärfen", L"Sharpening"},
    {L"Bildfilter", L"Image filter"},
    {L"Weich", L"Smooth"},
    {L"Scharf-weich", L"Sharp-smooth"},
    {L"Seitenverhältnis", L"Aspect ratio"},
    {L"Fenster füllen", L"Fill window"},
    {L"Bildschirm (Ultrawide)", L"Screen (ultrawide)"},
    {L"Vollbild", L"Fullscreen"},
    {L"Bildrate anzeigen", L"Show frame rate"},
    {L"Steuerung", L"Controls"},
    {L"Mehrspieler", L"Multiplayer"},
    {L"Lokaler Koop (experimentell)", L"Local co-op (experimental)"},
    {L"Spieleranzahl", L"Number of players"},
    // COOP_EXPLORATION_V022
    {L"Erkundungssteuerung", L"Exploration control"},
    {L"Nur Gastgeber", L"Host only"},
    {L"Alle Spieler", L"All players"},
    // COOP_BATTLE_ASSIGNMENT_V032
    {L"Spieler 1", L"Player 1"},
    {L"Spieler 2", L"Player 2"},
    {L"Spieler 3", L"Player 3"},
    {L"Spieler 4", L"Player 4"},
    {L"Kampf: Yuki", L"Battle: Yuki"},
    {L"Kampf: Alfina", L"Battle: Alfina"},
    {L"Kampf: Miranda", L"Battle: Miranda"},
    {L"Kampf: Alonso", L"Battle: Alonso"},
    // COOP_PLAYER_NAMES_V044
    {L"Spieler 1: Name", L"Player 1 name"},
    {L"Spieler 2: Name", L"Player 2 name"},
    {L"Spieler 3: Name", L"Player 3 name"},
    {L"Spieler 4: Name", L"Player 4 name"},
    {L"Standardname", L"Default name"},
    {L"Enter/Kreuz: Namen bearbeiten. Tastatur: bis zu 16 Zeichen. Leerer Name = Standard.", L"Enter/Cross: edit name. Keyboard: up to 16 characters. Empty name restores default."},
    {L"Namen eingeben (max. 16 Zeichen). Enter: speichern. Esc: abbrechen. Entf: löschen.", L"Type a name (max. 16 characters). Enter: save. Esc: cancel. Delete: clear."},
    // COOP_TURN_INDICATOR_V042
    {L"Zuganzeige", L"Turn indicator"},
    {L"Zeigt den aktiven Spieler bei der Befehlsauswahl im Kampf an. Unabhängig von der Vibration.", L"Shows the active player during battle command selection. Independent of vibration."},
    {L"Gastgeber", L"Host"},
    {L"Tastatur", L"Keyboard"},
    {L"Unbekannter Charakter", L"Unknown character"},
    // COOP_TURN_VIBRATION_V040
    {L"Zugvibration", L"Turn vibration"},
    {L"Vibriert beim Beginn der Befehlsauswahl. Benötigt aktivierte globale Vibration.", L"Vibrates when a character begins command selection. Requires global vibration to be enabled."},
    {L"Zugvibration Stärke", L"Vibration strength"},
    {L"Stärke des kurzen Hinweises: 10 bis 100 Prozent.", L"Turn notification strength: 10 to 100 percent."},
    {L"Zugvibration Dauer", L"Vibration duration"},
    {L"Dauer des Hinweises: 100, 200, 300 oder 500 Millisekunden.", L"Turn notification duration: 100, 200, 300 or 500 milliseconds."},
    {L"Kampf: Unbekannt", L"Battle: Unknown"},
    {L"Unbekannte Charaktere bleiben geteilt.", L"Unknown characters remain shared."},
    {L"Kampfzuweisung nach Charakter-ID. * = im aktuellen Kampfteam. Ist der Spieler getrennt, übernimmt der Gastgeber. Alle Spieler = geteilt.", L"Battle assignment by character ID. * = in the current battle party. The host takes over if the player is disconnected. All players = shared."},
    {L"Nur der aktive Gastgeber steuert die Erkundung. Menüs und unklare Situationen bleiben geteilt (experimentell).", L"Only the active host controls exploration. Menus and unknown contexts stay shared (experimental)."},
    {L"Lokaler Koop mit XInput und PlayStation-HID. Charaktere können Spielern im Kampf zugewiesen werden.", L"Local co-op with XInput and native PlayStation HID. Assign characters to players for battle commands."},
    {L"Reserviert 2 bis 4 Spielerplätze nach Verbindungsreihenfolge. Der erste verbundene reservierte Spieler ist Gastgeber.", L"Reserves 2 to 4 player seats in connection order. The first connected reserved player is the host."},
    {L"Kamera umkehren (rechter Stick links/rechts)", L"Invert camera (right stick left/right)"},
    {L"Interne Auflösung (ab Neustart)", L"Internal resolution (after restart)"},
    {L"Automatisch", L"Automatic"},
    {L"Lautstärke gesamt", L"Master volume"},
    {L"Musik", L"Music"},
    {L"Sprache", L"Voice"},
    {L"Effekte", L"Effects"},
    {L"Videos", L"Movies"},
    {L"Sprache (Language)", L"Language"},
    {L"Die Spieltexte wechseln beim nächsten Start.", L"The game text changes at the next start."},
    {L"Disc wechseln (Neustart)", L"Change disc (restart)"},
    {L"Nochmal bestätigen!", L"Confirm again!"},
    {L"Nicht gespeicherter Fortschritt geht verloren.", L"Unsaved progress will be lost."},
    {L"Savestates (Spielstand an jeder Stelle)", L"Savestates (save anywhere)"},
    {L"  (leer)", L"  (empty)"},
    {L"Savestate speichern (F5, Back+R1)", L"Save savestate (F5, Back+R1)"},
    {L"speichern", L"save"},
    {L"Savestate laden (F9, Back+L1)", L"Load savestate (F9, Back+L1)"},
    {L"laden", L"load"},
    {L"Tasten-/Controllerbelegung …", L"Keyboard/controller mapping …"},
    {L"öffnen", L"open"},
    {L"Zurück zum Spiel", L"Back to the game"},
    {L"Spiel beenden", L"Quit game"},
    {L"beenden", L"quit"},
    {L"↑↓ Auswahl    ←→ ändern    Kreuz/Enter: auswählen    Kreis/Esc/F1: schließen",
     L"↑↓ select    ←→ change    Cross/Enter: choose    Circle/Esc/F1: close"},
    {L"Zwischensequenz wird übersprungen …", L"Skipping the cutscene …"},
    {L"START: abbrechen", L"START: cancel"},
    // savestates (savestate.cpp)
    {L"Speichern läuft noch …", L"Still saving …"},
    {L" ist leer", L" is empty"},
    {L"Speichern gerade nicht möglich", L"Cannot save right now"},
    {L"Gespeichert in Slot ", L"Saved to slot "},
    {L"Speichern fehlgeschlagen", L"Saving failed"},
    {L"Laden fehlgeschlagen", L"Loading failed"},
    {L"Laden nicht möglich", L"Cannot load"},
    {L"Der Spielstand gehört zu Disc ", L"The savestate belongs to disc "},
    {L"Savestate einer anderen Programmversion", L"Savestate of another program version"},
    {L"Savestate unvollständig", L"Savestate incomplete"},
    {L" geladen", L" loaded"},
    {L"Zwischensequenz wird übersprungen", L"a cutscene is being skipped"},
    {L"während eines Films nicht möglich", L"not possible during a movie"},
    {L"Speicherkarte wird gerade benutzt", L"the memory card is in use"},
    {L"das Spiel ist noch nicht fertig gestartet", L"the game has not finished starting"},
    {L"Datei nicht gefunden", L"file not found"},
    {L"anderes Savestate-Format", L"different savestate format"},
    {L"Datei unvollständig", L"file incomplete"},
    {L"Entpacken nicht möglich", L"cannot decompress"},
    {L"Datei beschädigt", L"file damaged"},
    // first start: the player's disc image (main.cpp)
    {L"Grandia III (USA) Disc %d: Abbild deiner Disc wählen (ISO)", L"Grandia III (USA) disc %d: choose the image of your disc (ISO)"},
    {L"Grandia III braucht ein Abbild (ISO) deiner eigenen Disc 1 von Grandia III (USA). Bitte im nächsten Fenster auswählen; es wird nicht verändert oder kopiert.",
     L"Grandia III needs an image (ISO) of your own Grandia III (USA) disc 1. Please choose it in the next window; it is neither changed nor copied."},
    {L"Für Disc 2 braucht Grandia III das Abbild (ISO) deiner Disc 2 von Grandia III (USA). Bitte im nächsten Fenster auswählen.",
     L"For disc 2 Grandia III needs the image (ISO) of your Grandia III (USA) disc 2. Please choose it in the next window."},
    {L"Das ist kein Abbild von Grandia III (USA) Disc %d. Bitte das passende auswählen.",
     L"This is not an image of Grandia III (USA) disc %d. Please choose the right one."},
    // settings window (settings.cpp)
    {L"Grandia III  -  Einstellungen", L"Grandia III  -  Settings"},
    {L"Kreuz (\x2715)", L"Cross (\x2715)"},
    {L"Kreis (\x25CB)", L"Circle (\x25CB)"},
    {L"Quadrat (\x25A1)", L"Square (\x25A1)"},
    {L"Dreieck (\x25B3)", L"Triangle (\x25B3)"},
    {L"Steuerkreuz hoch", L"D-pad up"},
    {L"Steuerkreuz runter", L"D-pad down"},
    {L"Steuerkreuz links", L"D-pad left"},
    {L"Steuerkreuz rechts", L"D-pad right"},
    {L"L3 (linker Stick drücken)", L"L3 (press left stick)"},
    {L"R3 (rechter Stick drücken)", L"R3 (press right stick)"},
    {L"Rennen (gedrückt halten)", L"Run (hold)"},
    {L"Linker Stick drücken", L"Press left stick"},
    {L"Rechter Stick drücken", L"Press right stick"},
    {L"Stick ganz durchdrücken", L"Push the stick all the way"},
    {L"Taste 0x%02X", L"Key 0x%02X"},
    {L"Bitte zuerst eine Zeile in der Liste auswählen.", L"Please select a row in the list first."},
    {L"Rennen geht mit dem Controller über den Analogstick.", L"With a controller you run by pushing the analog stick all the way."},
    {L"Drücke jetzt die Taste für \"", L"Now press the key for \""},
    {L"Drücke jetzt die Controller-Taste für \"", L"Now press the controller button for \""},
    {L"\"  (Esc = abbrechen)", L"\"  (Esc = cancel)"},
    {L"Abgebrochen.", L"Cancelled."},
    {L"Zugewiesen: ", L"Assigned: "},
    {L"Kein Controller gefunden (XInput, DualShock 4 oder DualSense).  Esc = abbrechen", L"No controller found (XInput, DualShock 4 or DualSense).  Esc = cancel"},
    {L"aus", L"off"},
    {L"Das Spiel wird jetzt mit Disc 2 neu gestartet.\nNicht gespeicherter Fortschritt geht verloren.",
     L"The game now restarts with disc 2.\nUnsaved progress will be lost."},
    {L"Das Spiel wird jetzt mit Disc 1 neu gestartet.\nNicht gespeicherter Fortschritt geht verloren.",
     L"The game now restarts with disc 1.\nUnsaved progress will be lost."},
    {L"Disc wechseln", L"Change disc"},
    {L"Renderer und interne Auflösung werden beim nächsten Start des Spiels übernommen.",
     L"Renderer and internal resolution apply at the next start of the game."},
    {L"Interne Auflösung:", L"Internal resolution:"},
    {L"GPU (hohe Auflösung)", L"GPU (high resolution)"},
    {L"Seitenverhältnis:", L"Aspect ratio:"},
    {L"Bildfilter:", L"Image filter:"},
    {L"Pixel (scharf)", L"Pixel (sharp)"},
    {L"Bilinear (weich)", L"Bilinear (smooth)"},
    {L"Scharf-bilinear", L"Sharp bilinear"},
    {L"Widescreen (Taste F6)", L"Widescreen (key F6)"},
    {L"Menüs/Texte im 4:3-Format (Widescreen)", L"Menus/text in 4:3 format (widescreen)"},
    {L"Vollbild (Taste F11 / Alt+Enter)", L"Fullscreen (F11 / Alt+Enter)"},
    {L"VSync (kein Tearing)", L"VSync (no tearing)"},
    {L"Bildrate anzeigen (F7)", L"Show frame rate (F7)"},
    {L"HD-Texturen (Ordner \"textures\", Taste F8)", L"HD textures (folder \"textures\", key F8)"},
    {L"60 fps (experimentell, Taste F3)", L"60 fps (experimental, key F3)"},
    {L"Nachschärfen:", L"Sharpening:"},
    {L"Renderer/Auflösung gelten ab nächstem Start.", L"Renderer/resolution apply at the next start."},
    {L"Disc 2 (Neustart)", L"Disc 2 (restart)"},
    {L"Musik:", L"Music:"},
    {L"Sprache:", L"Voice:"},
    {L"Effekte:", L"Effects:"},
    {L"Videos:", L"Movies:"},
    {L"Gesamt:", L"Master:"},
    {L"Steuerung", L"Controls"},
    {L"PS2-Taste", L"PS2 button"},
    {L"Tastatur", L"Keyboard"},
    {L"Tastaturtaste ändern", L"Change key"},
    {L"Controllertaste ändern", L"Change button"},
    {L"Standardbelegung", L"Defaults"},
    {L"Zeile auswählen (Doppelklick = Tastaturtaste ändern).", L"Select a row (double-click = change key)."},
    {L"Speichern", L"Save"},
    {L"Abbrechen", L"Cancel"},
    {L"Standardbelegung wiederhergestellt (wird mit \"Speichern\" übernommen).", L"Default mapping restored (applied with \"Save\")."},
    {L"Wähle einen von 10 Plätzen. „Auto“ wird nach jedem Kartenwechsel von selbst beschrieben.", L"Pick one of 10 slots. \"Auto\" is written by itself after every map change."},
    {L"Speichert genau diese Stelle im gewählten Slot.", L"Saves this exact moment into the chosen slot."},
    {L"Lädt den gewählten Slot. Nicht gespeicherter Fortschritt geht verloren.", L"Loads the chosen slot. Unsaved progress is lost."},
    {L"Legt ein paar Sekunden nach jedem Kartenwechsel einen Savestate im Slot „Auto“ an.", L"A few seconds after every map change, a savestate goes into slot \"Auto\"."},
    {L"Wechselt zwischen Fenster und Vollbild (auch F11).", L"Switches between window and full screen (also F11)."},
    {L"Form des Bildes: 4:3 wie früher, 16:9, 16:10 (Steam Deck) oder die Form des Bildschirms (Ultrawide).", L"Shape of the picture: 4:3 as on the PS2, 16:9, 16:10 (Steam Deck) or the shape of the screen (ultrawide)."},
    {L"Die 3D-Welt wird breiter statt gestreckt. Für echtes 4:3 ausschalten.", L"The 3D world gets wider instead of stretched. Switch off for real 4:3."},
    {L"Menüs, Textfenster und Anzeigen behalten im Breitbild ihre ursprüngliche Form.", L"Menus, text windows and the HUD keep their original shape in widescreen."},
    {L"Wie fein das Bild berechnet wird. „Automatisch“ passt zum Bildschirm; höher kostet Grafikleistung.", L"How finely the picture is rendered. \"Automatic\" fits your screen; higher needs a stronger GPU."},
    {L"Pixel: hart. Weich: geglättet. Scharf-weich: glatt, aber knackig.", L"Pixel: hard edges. Smooth: softened. Sharp-smooth: smooth but crisp."},
    {L"0 % = Unschärfe deaktiviert; 100 % = Original. Zwischenwerte reduzieren die Bildversätze.", L"0 % = disabled; 100 % = original. Intermediate values reduce image offsets."},
    {L"Macht Kanten und Texturen schärfer. Aus = wie berechnet.", L"Makes edges and textures crisper. Off = as rendered."},
    {L"Nutzt das HD-Texturpaket im Ordner „textures“, falls vorhanden.", L"Uses the HD texture pack in the \"textures\" folder, if there is one."},
    {L"Glättet die Schrift der Spieltexte bei hoher Auflösung.", L"Smooths the game's text font at high resolutions."},
    {L"Entfernt die schwarzen Balken in Zwischensequenzen und Kämpfen.", L"Removes the black bars in cutscenes and battles."},
    {L"Doppelte Bildrate beim Laufen durch die Welt. Zwischensequenzen bleiben bei 30.", L"Double frame rate while exploring. Cutscenes stay at 30."},
    {L"60 fps auch in Kämpfen. Braucht mehr Leistung.", L"60 fps in battles too. Needs more power."},
    {L"Gleicht die Bildausgabe mit dem Monitor ab und verhindert Bildrisse.", L"Syncs the picture with the monitor and prevents tearing."},
    {L"Zeigt die Bilder pro Sekunde in der Ecke an.", L"Shows the frames per second in the corner."},
    {L"START spult eine Zwischensequenz unsichtbar bis zu ihrem Ende vor.", L"START fast-forwards a cutscene invisibly to its end."},
    {L"Jeder Film lässt sich mit START oder SELECT abbrechen.", L"Every movie can be skipped with START or SELECT."},
    {L"Aus: Monster im Feld starten keinen Kampf. Story- und Bosskämpfe bleiben.", L"Off: monsters in the field start no battle. Story and boss battles stay."},
    {L"Vervielfacht die Erfahrungspunkte nach jedem Kampf (x1 = Original).", L"Multiplies the experience after every battle (x1 = original)."},
    {L"Vervielfacht das Gold nach jedem Kampf (x1 = Original).", L"Multiplies the gold after every battle (x1 = original)."},
    {L"Sprache der Spieltexte und Menüs. Wirkt beim nächsten Start.", L"Language of the game texts and menus. Takes effect at the next start."},
    {L"Untertitel zu allen gesprochenen Zwischensequenzen und Filmen.", L"Subtitles for all voiced cutscenes and movies."},
    {L"Japanische Originalstimmen. Braucht deine japanische Disc 1 als ISO.", L"Original Japanese voices. Needs your Japanese disc 1 as an ISO."},
    {L"Größere Textfenster für kleine Bildschirme. „Auto“: nur auf dem Steam Deck.", L"Bigger text windows for small screens. \"Auto\": only on the Steam Deck."},
    {L"Lautstärke des ganzen Spiels.", L"Volume of the whole game."},
    {L"Lautstärke der Musik.", L"Volume of the music."},
    {L"Lautstärke der Stimmen in Zwischensequenzen und Kämpfen.", L"Volume of the voices in cutscenes and battles."},
    {L"Lautstärke der Geräusche und Effekte.", L"Volume of sounds and effects."},
    {L"Lautstärke der Filme.", L"Volume of the movies."},
    {L"Wie schnell der rechte Stick die Kamera dreht (100 % = Original).", L"How fast the right stick turns the camera (100 % = original)."},
    {L"Dreht die Richtung des rechten Sticks links/rechts um.", L"Reverses the right stick's left/right direction."},
    {L"Rüttelfunktion des Controllers.", L"Controller rumble."},
    {L"Öffnet das Fenster für die Tastatur- und Controllerbelegung.", L"Opens the keyboard and controller mapping window."},
    {L"Fragt beim Start GitHub nach einer neuen Version. Über dich wird nichts gesendet.", L"Asks GitHub for a new version at start. Nothing about you is sent."},
    {L"Macht dieses Menü größer oder kleiner.", L"Makes this menu bigger or smaller."},
    {L"Startet das Spiel mit der anderen Disc neu.", L"Restarts the game with the other disc."},
    {L"Schließt das Menü (auch Esc, F1 oder Kreis).", L"Closes the menu (also Esc, F1 or circle)."},
    {L"Beendet das Spiel. Vorher speichern!", L"Quits the game. Save first!"},
    {L"L1/R1 oder Q/E: Reiter    ↑↓ Auswahl    ←→ ändern    Kreuz/Enter: auswählen    Kreis/Esc/F1: schließen", L"L1/R1 or Q/E: tabs    ↑↓ select    ←→ change    Cross/Enter: choose    Circle/Esc/F1: close"},
};

bool ui_german() { return config().language == "de"; }

const wchar_t* tr(const wchar_t* de) {
    if (!de || ui_german()) return de;
    static const std::unordered_map<std::wstring, const wchar_t*> map = [] {
        std::unordered_map<std::wstring, const wchar_t*> m;
        for (auto& t : TEXTS) m[t[0]] = t[1];
        return m;
    }();
    auto it = map.find(de);
    return it == map.end() ? de : it->second;
}

std::wstring tr(const std::wstring& de) { return tr(de.c_str()); }

// "en" and every lang\<code>.tsv (a two-letter code) next to the executable
std::vector<std::string> languages() {
    std::vector<std::string> v{"en"};
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((exe_dir() + "\\lang\\*.tsv").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            std::string n = fd.cFileName;
            if (n.size() == 6 && n.compare(2, 4, ".tsv") == 0) {
                std::string code = n.substr(0, 2);
                for (char& ch : code) ch = (char)tolower((unsigned char)ch);
                if (code != "en") v.push_back(code);
            }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    return v;
}

std::wstring language_name(const std::string& code) {
    if (code == "en") return L"English";
    if (code == "de") return L"Deutsch";
    if (code == "fr") return L"Français";
    if (code == "es") return L"Español";
    if (code == "it") return L"Italiano";
    return std::wstring(code.begin(), code.end());
}

}  // namespace platform
