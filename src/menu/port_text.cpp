// Localized port text

#include "menu/port_text.h"

#include "menu/guest.h"
#include "menu/language.h"

#include <rex/logging/log_category.h>

#include <format>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>

namespace sst::text
{
  namespace
  {
    using sst::menu::Load32;

    // English to French, German, Spanish and Italian; short A-Z menu text (~14 letters per label).
    struct Entry
    {
      const char *en, *fr, *de, *es, *it;
    };

    constexpr Entry kTexts[] = {
        // VIDEO settings (including pause menu)
        // Touch controls, EXTRAS and results buttons
        {"THERMAL MODE", "MODE THERMIQUE", "HITZEMODUS", "MODO TERMICO", "MODALITA TERMICA"},
        {"30 FPS", "30 IPS", "30 FPS", "30 FPS", "30 FPS"},
        {"BACK", "RETOUR", "ZURUECK", "ATRAS", "INDIETRO"},
        {"CONFIRM", "CONFIRMER", "BESTAETIGEN", "CONFIRMAR", "CONFERMA"},
        {"EXTRAS", "BONUS", "EXTRAS", "EXTRAS", "EXTRA"},
        {"TOUCH CONTROLS", "COMMANDES TACTILES", "TOUCH-STEUERUNG", "CONTROLES TACTILES", "COMANDI TOUCH"},
        {"TOUCH SCREEN", "ECRAN TACTILE", "TOUCHSCREEN", "PANTALLA TACTIL", "TOUCH SCREEN"},
        {"MODIFY TOUCH LAYOUT", "MODIFIER DISPOSITION", "LAYOUT ANPASSEN", "EDITAR DISENO", "MODIFICA LAYOUT"},
        {"RESET TOUCH LAYOUT", "REINIT. DISPOSITION", "LAYOUT ZURUECKSETZEN", "RESTABLECER DISENO", "RIPRISTINA LAYOUT"},
        {"JOYSTICK", "JOYSTICK", "STICK", "JOYSTICK", "JOYSTICK"},
        {"DYNAMIC", "DYNAMIQUE", "DYNAMISCH", "DINAMICO", "DINAMICO"},
        {"FIXED", "FIXE", "FEST", "FIJO", "FISSO"},
        {"VIBRATION", "VIBRATION", "VIBRATION", "VIBRACION", "VIBRAZIONE"},
        {"GREEN BUTTON", "BOUTON VERT", "GRUENE TASTE", "BOTON VERDE", "TASTO VERDE"},
        {"RED BUTTON", "BOUTON ROUGE", "ROTE TASTE", "BOTON ROJO", "TASTO ROSSO"},
        {"STAR BUTTON", "BOUTON ETOILE", "STERNTASTE", "BOTON ESTRELLA", "TASTO STELLA"},
        {"FIGURE BUTTON", "BOUTON PERSO", "FIGURTASTE", "BOTON FIGURA", "TASTO FIGURA"},
        {"CAMERA BUTTON", "BOUTON CAMERA", "KAMERATASTE", "BOTON CAMARA", "TASTO CAMERA"},
        {"PAUSE BUTTON", "BOUTON PAUSE", "PAUSETASTE", "BOTON PAUSA", "TASTO PAUSA"},
        {"LEFT THUMB", "POUCE GAUCHE", "LINKER DAUMEN", "PULGAR IZQ.", "POLLICE SIN."},
        {"TOPSPIN SHOT", "COUP LIFTE", "TOPSPIN", "GOLPE LIFTADO", "TOPSPIN"},
        {"SLICE SHOT", "COUP COUPE", "SLICE", "GOLPE CORTADO", "COLPO TAGLIATO"},
        {"SUPERSTAR", "SUPERSTAR", "SUPERSTAR", "SUPERSTAR", "SUPERSTAR"},
        {"MOVE PARTNER", "BOUGER PARTENAIRE", "PARTNER BEWEGEN", "MOVER COMPANERO", "MUOVI COMPAGNO"},
        {"MOVE PLAYER", "BOUGER JOUEUR", "SPIELER BEWEGEN", "MOVER JUGADOR", "MUOVI GIOCATORE"},
        {"CHANGE VIEW", "CHANGER VUE", "ANSICHT WECHSELN", "CAMBIAR VISTA", "CAMBIA VISUALE"},
        {"PAUSE GAME", "PAUSE", "PAUSE", "PAUSAR JUEGO", "PAUSA"},
        {"PAUSE", "PAUSE", "PAUSE", "PAUSA", "PAUSA"},
        {"REACTIVE RING MONITORS", "ECRANS REACTIFS", "REAKTIVE MONITORE", "MONITORES REACTIVOS", "MONITOR REATTIVI"},
        {"WII/PS2 RING MONITORS", "ECRANS WII/PS2", "WII/PS2-MONITORE", "MONITORES WII/PS2", "MONITOR WII/PS2"},
        {"CONTINUE", "CONTINUER", "WEITER", "CONTINUAR", "CONTINUA"},
        {"RETRY", "REESSAYER", "NOCHMAL", "REINTENTAR", "RIPROVA"},
        {"RETURN", "RETOUR", "ZURUECK", "VOLVER", "INDIETRO"},
        {"RETURN TO MAIN MENU", "MENU PRINCIPAL", "HAUPTMENUE", "MENU PRINCIPAL", "MENU PRINCIPALE"},
        {"RETURN TO MISSION SELECT", "CHOIX DE MISSION", "MISSIONSAUSWAHL", "ELEGIR MISION", "SCELTA MISSIONE"},
        {"TOUCH SCREEN TO CONTINUE", "TOUCHEZ L'ECRAN POUR CONTINUER", "BILDSCHIRM BERUEHREN, UM FORTZUFAHREN", "TOCA LA PANTALLA PARA CONTINUAR", "TOCCA LO SCHERMO PER CONTINUARE"},
        {"This game saves your progress automatically. Do not close the app or turn off your device while the game is saving.",
         "Ce jeu sauvegarde automatiquement votre progression. Ne fermez pas l'application et n'\u00e9teignez pas votre appareil pendant la sauvegarde.",
         "Dieses Spiel speichert deinen Fortschritt automatisch. Schlie\u00dfe die App nicht und schalte dein Ger\u00e4t nicht aus, w\u00e4hrend gespeichert wird.",
         "Este juego guarda tu progreso autom\u00e1ticamente. No cierres la aplicaci\u00f3n ni apagues el dispositivo mientras se guarda.",
         "Questo gioco salva i tuoi progressi automaticamente. Non chiudere l'app e non spegnere il dispositivo durante il salvataggio."},
        {"QUALITY PRESET", "QUALITE", "QUALITAET", "CALIDAD", "QUALITA"},
        {"PRESET", "QUALITE", "QUALITAET", "CALIDAD", "QUALITA"},
        {"FULLSCREEN", "PLEIN ECRAN", "VOLLBILD", "PANT. COMPLETA", "SCHERMO INTERO"},
        {"SHADOWS", "OMBRES", "SCHATTEN", "SOMBRAS", "OMBRE"},
        {"SHADOW RES", "RES. OMBRES", "SCHATTENAUFL.", "RES. SOMBRAS", "RIS. OMBRE"},
        {"CHAR SHADOWS", "OMBRES PERSOS", "FIGURSCHATTEN", "SOMBRAS FIGURA", "OMBRE FIGURE"},
        {"COURT SHADOWS", "OMBRES COURT", "FELDSCHATTEN", "SOMBRAS PISTA", "OMBRE CAMPO"},
        {"BLOOM", "BLOOM", "BLOOM", "RESPLANDOR", "BAGLIORE"},
        {"COURT DETAIL", "DETAILS COURT", "FELDDETAILS", "DETALLE PISTA", "DETTAGLI CAMPO"},
        {"MODEL DETAIL", "DETAILS MODELES", "MODELLDETAILS", "DETALLE MODELOS", "DETTAGLI MODELLI"},
        {"REFLECTIONS", "REFLETS", "SPIEGELUNGEN", "REFLEJOS", "RIFLESSI"},
        {"SHADER QUALITY", "SHADERS", "SHADER", "SHADERS", "SHADER"},
        {"RESOLUTION", "RESOLUTION", "AUFLOESUNG", "RESOLUCION", "RISOLUZIONE"},
        {"ASPECT RATIO", "FORMAT", "BILDFORMAT", "FORMATO", "FORMATO"},
        {"RENDER SCALE", "ECHELLE RENDU", "RENDERSKALA", "ESCALA RENDER", "SCALA RENDER"},
        {"ANTI-ALIASING", "ANTICRENELAGE", "KANTENGLAETT.", "ANTIALIASING", "ANTIALIASING"},
        {"AA LEVEL", "NIVEAU AA", "AA-STUFE", "NIVEL AA", "LIVELLO AA"},
        {"FPS LIMIT", "LIMITE FPS", "FPS-LIMIT", "LIMITE FPS", "LIMITE FPS"},
        {"FPS COUNTER", "COMPTEUR FPS", "FPS-ANZEIGE", "CONTADOR FPS", "CONTATORE FPS"},
        {"VSYNC", "VSYNC", "VSYNC", "VSYNC", "VSYNC"},
        {"BRIGHTNESS", "LUMINOSITE", "HELLIGKEIT", "BRILLO", "LUMINOSITA"},
        {"LOW", "BASSE", "NIEDRIG", "BAJA", "BASSA"},
        {"MEDIUM", "MOYENNE", "MITTEL", "MEDIA", "MEDIA"},
        {"VERY LOW", "TRES BASSE", "SEHR NIEDRIG", "MUY BAJA", "MOLTO BASSA"},
        {"HIGH", "HAUTE", "HOCH", "ALTA", "ALTA"},
        {"CUSTOM", "PERSO", "EIGENE", "PERSONAL.", "PERSONAL."},
        {"ON", "OUI", "AN", "SI", "SI"},
        {"OFF", "NON", "AUS", "NO", "NO"},
        {"FAST", "RAPIDE", "SCHNELL", "RAPIDO", "VELOCE"},
        {"ACCURATE", "PRECIS", "GENAU", "PRECISO", "PRECISO"},
        {"N/A", "N/D", "K.A.", "N/D", "N/D"},
        {"NONE", "AUCUN", "KEINE", "NINGUNO", "NESSUNO"},
        {"RESTART", "REDEMARRER", "NEUSTART", "REINICIAR", "RIAVVIO"},

        // Settings > GENERAL
        {"LANGUAGE", "LANGUE", "SPRACHE", "IDIOMA", "LINGUA"},

        // CONTROLS > KEY BINDINGS
        {"KEY BINDINGS", "TOUCHES", "TASTENBELEGUNG", "TECLAS", "TASTI"},
        {"Key Bindings", "Touches", "Tastenbelegung", "Teclas", "Tasti"},
        {"Reset to Defaults", "Par défaut", "Standard", "Predeterminado", "Predefiniti"},
        {"KEYBOARD PLAYER", "JOUEUR CLAVIER", "TASTATUR", "TECLADO", "TASTIERA"},
        {"SEPARATE", "SEPARE", "GETRENNT", "SEPARADO", "SEPARATO"},
        {"SHARED WITH 1P", "AVEC 1P", "MIT 1P", "CON 1P", "CON 1P"},
        {"PRESS A KEY", "APPUYEZ", "TASTE DRUECKEN", "PULSA TECLA", "PREMI TASTO"},
        {"MOVE UP", "MOUV. HAUT", "NACH OBEN", "MOVER ARRIBA", "MUOVI SU"},
        {"MOVE DOWN", "MOUV. BAS", "NACH UNTEN", "MOVER ABAJO", "MUOVI GIU"},
        {"MOVE LEFT", "MOUV. GAUCHE", "NACH LINKS", "MOVER IZQ.", "MUOVI SINISTRA"},
        {"MOVE RIGHT", "MOUV. DROITE", "NACH RECHTS", "MOVER DER.", "MUOVI DESTRA"},
        {"A BUTTON", "BOUTON A", "TASTE A", "BOTON A", "TASTO A"},
        {"B BUTTON", "BOUTON B", "TASTE B", "BOTON B", "TASTO B"},
        {"X BUTTON", "BOUTON X", "TASTE X", "BOTON X", "TASTO X"},
        {"Y BUTTON", "BOUTON Y", "TASTE Y", "BOTON Y", "TASTO Y"},
        {"LEFT BUMPER", "BOUTON LB", "TASTE LB", "BOTON LB", "TASTO LB"},
        {"RIGHT BUMPER", "BOUTON RB", "TASTE RB", "BOTON RB", "TASTO RB"},
        {"LEFT TRIGGER", "GACHETTE LT", "TRIGGER LT", "GATILLO LT", "GRILLETTO LT"},
        {"RIGHT TRIGGER", "GACHETTE RT", "TRIGGER RT", "GATILLO RT", "GRILLETTO RT"},
        {"BACK BUTTON", "BOUTON BACK", "TASTE BACK", "BOTON BACK", "TASTO BACK"},
        {"START BUTTON", "BOUTON START", "TASTE START", "BOTON START", "TASTO START"},
        {"D-PAD UP", "CROIX HAUT", "KREUZ OBEN", "CRUCETA ARRIBA", "CROCE SU"},
        {"D-PAD DOWN", "CROIX BAS", "KREUZ UNTEN", "CRUCETA ABAJO", "CROCE GIU"},
        {"D-PAD LEFT", "CROIX GAUCHE", "KREUZ LINKS", "CRUCETA IZQ.", "CROCE SINISTRA"},
        {"D-PAD RIGHT", "CROIX DROITE", "KREUZ RECHTS", "CRUCETA DER.", "CROCE DESTRA"},

        // Main menu
        {"CONTROLS", "COMMANDES", "STEUERUNG", "CONTROLES", "COMANDI"},
        {"ONLINE PLAY", "JEU EN LIGNE", "ONLINE-SPIEL", "JUEGO ONLINE", "GIOCO ONLINE"},
        {"QUIT", "QUITTER", "BEENDEN", "SALIR", "ESCI"},
        {"QUICK PLAY", "PARTIE RAPIDE", "SCHNELLES SPIEL", "PARTIDA RAPIDA", "PARTITA RAPIDA"},
        {"Jump straight into a match.", "Lancez directement un match.", "Direkt in ein Match einsteigen.", "Entra directamente en un partido.", "Entra subito in una partita."},
        {"Close the game and return to the desktop.", "Fermer le jeu et revenir au bureau.", "Das Spiel beenden und zum Desktop zurückkehren.", "Cerrar el juego y volver al escritorio.", "Chiudi il gioco e torna al desktop."},
        {"Are you sure you want to quit to the desktop?", "Voulez-vous vraiment quitter et revenir au bureau ?", "Möchtest du das Spiel wirklich beenden?", "¿Seguro que quieres salir al escritorio?", "Vuoi davvero uscire e tornare al desktop?"},

        // Restart dialog
        {"RESTART REQUIRED", "REDÉMARRAGE REQUIS", "NEUSTART ERFORDERLICH", "REINICIO NECESARIO", "RIAVVIO NECESSARIO"},
        {"The game needs to restart to apply the new settings. Restart now?",
         "Le jeu doit red\u00e9marrer pour appliquer les nouveaux param\u00e8tres. Red\u00e9marrer maintenant ?",
         "Das Spiel muss neu gestartet werden, um die neuen Einstellungen zu \u00fcbernehmen. Jetzt neu starten?",
         "El juego debe reiniciarse para aplicar los nuevos ajustes. \u00bfReiniciar ahora?",
         "Il gioco deve essere riavviato per applicare le nuove impostazioni. Riavviare ora?"},
        {"The game needs to restart to apply the new settings. The app will now close and you will need to reopen. Close now?",
         "Le jeu doit red\u00e9marrer pour appliquer les nouveaux param\u00e8tres. L'application va se fermer et vous devrez la rouvrir. Fermer maintenant ?",
         "Das Spiel muss neu gestartet werden, um die neuen Einstellungen zu \u00fcbernehmen. Die App wird jetzt geschlossen und muss erneut ge\u00f6ffnet werden. Jetzt schlie\u00dfen?",
         "El juego debe reiniciarse para aplicar los nuevos ajustes. La aplicaci\u00f3n se cerrar\u00e1 y tendr\u00e1s que volver a abrirla. \u00bfCerrar ahora?",
         "Il gioco deve essere riavviato per applicare le nuove impostazioni. L'app verr\u00e0 chiusa e dovrai riaprirla. Chiudere ora?"},
        {"The game will now restart to apply the new settings.", "Le jeu va redémarrer pour appliquer les nouveaux paramètres.",
         "Das Spiel wird neu gestartet, um die neuen Einstellungen zu übernehmen.",
         "El juego se reiniciará para aplicar los nuevos ajustes.",
         "Il gioco verrà riavviato per applicare le nuove impostazioni."},

        // Achievements
        {"ACHIEVEMENT UNLOCKED", "SUCCÈS DÉBLOQUÉ", "ERFOLG FREIGESCHALTET", "LOGRO DESBLOQUEADO", "OBIETTIVO SBLOCCATO"},
        {"UNLOCKED", "DÉBLOQUÉ", "FREIGESCHALTET", "DESBLOQUEADO", "SBLOCCATO"},
    };

    // Language column (-1: English)
    int Column()
    {
      switch (sst::lang::Current())
      {
      case sst::lang::kFrench:
        return 0;

      case sst::lang::kGerman:
        return 1;

      case sst::lang::kSpanish:
        return 2;

      case sst::lang::kItalian:
        return 3;

      default:
        return -1;
      }
    }

    const std::unordered_map<std::string_view, const Entry *> &Index()
    {
      static const auto index = []
      {
        std::unordered_map<std::string_view, const Entry *> m;

        for (const Entry &e : kTexts)
          m.emplace(e.en, &e);

        return m;
      }();
      return index;
    }

    uint8_t *GuestBase()
    {
      auto *memory = sst::GuestSpace();
      return memory ? memory->GetVirtualMembase() : nullptr;
    }

    // Language files and font glyphs
    struct Fonts
    {
      std::mutex mutex;
      std::map<std::string, uint32_t, std::less<>> files;                                // Stem -> latest buffer
      std::map<std::string, std::string, std::less<>> file_names;                        // Stem -> filename without .dat (e.g. "global_en")
      std::map<std::string, uint32_t, std::less<>> gpu_files;                            // GPU filename without .gpu -> buffer
      std::map<std::string, std::map<uint32_t, std::set<uint32_t>>, std::less<>> glyphs; // Stem -> font (0: all) -> characters
    } g_fonts;

    constexpr uint32_t kChunkMagic = 0x44332211, kFontTag = 0x464F4E54; // "FONT"

    // Read characters per font (0: all); false if file unavailable or invalid.
    bool ReadFonts(uint8_t *base, uint32_t buffer, std::map<uint32_t, std::set<uint32_t>> &out)
    {
      uint32_t at = buffer;

      for (int n = 0; n < 64; ++n)
      {
        const uint32_t tag = Load32(base, at), size = Load32(base, at + 4), data = Load32(base, at + 8);

        if (!tag || size < 16 || size > 0x400000 || Load32(base, at + 12) != kChunkMagic)
          return false;

        if (tag == kFontTag)
        {
          const uint32_t d = at + 16, count = Load32(base, d + 8);

          if (count == 0 || count > 64)
            return false;

          for (uint32_t f = 0; f < count; ++f)
          {
            const uint32_t e = d + 12 + 0x20 * f;
            const uint32_t hash = Load32(base, e), glyphs = Load32(base, e + 4) >> 16, go = Load32(base, e + 8);

            // Chunk-relative glyph offset or relocated address
            const uint32_t glyph_base = go >= buffer ? go : d + go;

            if (glyphs > 0x800 || (go < buffer && go + 0x18 * glyphs > data))
              return false;

            for (uint32_t i = 0; i < glyphs; ++i)
            {
              const uint32_t ch = Load32(base, glyph_base + 0x18 * i + 4) >> 16;
              out[hash].insert(ch);
              out[0].insert(ch);
            }
          }

          return !out.empty();
        }

        at += size;
      }

      return false;
    }

    // Atlas: PTEX entries (hash, 8 UV floats, page), 52-byte page headers (fetch +0x1C); FONT glyphs (0x18 bytes: PTEX hash, char:x, y:w, h:xoff, advance:ascent, flags; packed 16-bit pairs).
    std::string g_atlas_failure; // Last ReadAtlas error; g_fonts.mutex

    bool ReadAtlas(uint8_t *base, uint32_t buffer, uint32_t gpu, uint32_t font, sst::text::FontAtlas &out)
    {
      auto fail = [](std::string why)
      {
        g_atlas_failure = std::move(why);
        return false;
      };

      uint32_t at = buffer, ptex = 0, ptex_end = 0, fonts = 0;

      for (int n = 0; n < 64 && (!ptex || !fonts); ++n)
      {
        const uint32_t tag = Load32(base, at), size = Load32(base, at + 4);

        if (!tag || size < 16 || size > 0x400000 || Load32(base, at + 12) != kChunkMagic)
          break;

        if (tag == 0x50544558u) // "PTEX"
          ptex = at + 16, ptex_end = at + size;
        else if (tag == kFontTag)
          fonts = at + 16;

        at += size;
      }

      if (!ptex || !fonts)
        return fail("no PTEX / FONT chunk");

      auto in_chunk = [&](uint32_t v, uint32_t chunk)
      { return v >= buffer ? v : chunk + v; }; // Relative offset or relocated address

      // Font glyphs
      const uint32_t count = Load32(base, fonts + 8);
      uint32_t glyphs = 0, glyph_count = 0;

      for (uint32_t f = 0; f < count && f < 64; ++f)
      {
        const uint32_t e = fonts + 12 + 0x20 * f;

        if (Load32(base, e) == font)
          glyph_count = Load32(base, e + 4) >> 16, glyphs = in_chunk(Load32(base, e + 8), fonts);
      }

      if (!glyphs || !glyph_count || glyph_count > 0x800)
        return fail("font not in the file");

      // Glyph PTEX page
      const uint32_t ptex_hash = Load32(base, glyphs), n = Load32(base, ptex), pages = Load32(base, ptex + 4), table = Load32(base, ptex + 8);

      // Page table offset may be relocated
      const uint32_t page_table = in_chunk(table, ptex);

      if (n > 4096 || pages == 0 || pages > 64 || page_table < ptex || page_table + 8 * pages > ptex_end)
        return fail("PTEX page table");

      float u0 = -1, v0 = -1;
      uint32_t page = 0;

      for (uint32_t i = 0; i < n; ++i)
      {
        const uint32_t e = ptex + 12 + 40 * i;

        if (Load32(base, e) == ptex_hash)
        {
          u0 = std::bit_cast<float>(Load32(base, e + 4));
          v0 = std::bit_cast<float>(Load32(base, e + 8));
          page = Load32(base, e + 36);
        }
      }

      if (u0 < 0 || page >= pages)
        return fail("glyphs' PTEX entry");

      const uint32_t header = in_chunk(Load32(base, page_table + 8 * page), ptex);

      for (int k = 0; k < 6; ++k)
        out.fetch[k] = Load32(base, header + 0x1C + 4 * k);

      out.page_w = (out.fetch[2] & 0x1FFF) + 1;
      out.page_h = ((out.fetch[2] >> 13) & 0x1FFF) + 1;

      if ((out.fetch[0] & 3) != 2 || out.page_w > 4096 || out.page_h > 4096)
        return fail(std::format("page header {:08X}: not a fetch constant ({:08X} {:08X} {:08X})", header, out.fetch[0], out.fetch[1], out.fetch[2]));

      // If missing, use the .gpu page offset (table word 2) to set the physical fetch address.
      if (!(out.fetch[1] & ~0xFFFu) && gpu)
        out.fetch[1] = (out.fetch[1] & 0xFFFu) | ((gpu + Load32(base, page_table + 8 * page + 4)) & 0x1FFFF000u);

      if (!(out.fetch[1] & ~0xFFFu))
        return fail(std::format("page header {:08X}: no data address yet ({:08X} {:08X} {:08X})", header, out.fetch[0], out.fetch[1], out.fetch[2]));

      const uint32_t ox = uint32_t(std::lround(u0 * float(out.page_w))), oy = uint32_t(std::lround(v0 * float(out.page_h)));
      out.cell = out.ascent = 0;

      for (uint32_t i = 0; i < glyph_count; ++i)
      {
        const uint32_t g = glyphs + 0x18 * i;
        const uint32_t w1 = Load32(base, g + 4), w2 = Load32(base, g + 8), w3 = Load32(base, g + 12), w4 = Load32(base, g + 16);
        const uint32_t ch = w1 >> 16;

        if (ch < 0x20 || ch >= 0x80)
          continue;

        sst::text::FontGlyph &fg = out.glyphs[ch - 0x20];
        fg.x = uint16_t(ox + (w1 & 0xFFFF));
        fg.y = uint16_t(oy + (w2 >> 16));
        fg.w = uint16_t(w2 & 0xFFFF);
        fg.h = uint16_t(w3 >> 16);
        fg.xoff = int16_t(w3 & 0xFFFF);
        fg.advance = uint16_t(w4 >> 16);
        fg.ascent = int16_t(w4 & 0xFFFF); // Signed ascent ('_' is -2)
        out.has[ch - 0x20] = true;
        out.cell = std::max<uint32_t>(out.cell, fg.h);
        out.ascent = std::max<uint32_t>(out.ascent, uint32_t(std::max<int>(fg.ascent, 0)));
      }

      return out.cell > 0 || fail("no glyphs");
    }

    // Cached scene characters (font 0: all); null if unknown. Requires g_fonts.mutex.
    const std::set<uint32_t> *Glyphs(uint8_t *base, std::string_view stem, uint32_t font)
    {
      auto known = g_fonts.glyphs.find(stem);

      if (known == g_fonts.glyphs.end())
      {
        const auto file = g_fonts.files.find(stem);

        if (file == g_fonts.files.end())
          return nullptr;

        std::map<uint32_t, std::set<uint32_t>> fonts;

        if (!ReadFonts(base, file->second, fonts))
          return nullptr;

        REXLOG_INFO("[sst-text] {} language file: {} fonts", stem, fonts.size() - 1);
        known = g_fonts.glyphs.emplace(std::string(stem), std::move(fonts)).first;
      }

      const auto it = known->second.find(font);
      return it != known->second.end() ? &it->second : nullptr;
    }

    uint32_t NextCodePoint(const std::string &s, size_t &i)
    {
      const uint8_t c = uint8_t(s[i++]);

      if (c < 0x80)
        return c;

      const int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2
                                    : c >= 0xC0   ? 1
                                                  : -1;

      if (extra < 0)
        return 0xFFFD;

      uint32_t cp = c & (0x3F >> extra);

      for (int k = 0; k < extra; ++k)
      {
        if (i >= s.size() || (uint8_t(s[i]) & 0xC0) != 0x80)
          return 0xFFFD;

        cp = (cp << 6) | (uint8_t(s[i++]) & 0x3F);
      }

      return cp;
    }

    void AppendUtf8(std::string &out, uint32_t cp)
    {
      if (cp < 0x80)
      {
        out += char(cp);
      }
      else if (cp < 0x800)
      {
        out += char(0xC0 | (cp >> 6));
        out += char(0x80 | (cp & 0x3F));
      }
      else
      {
        out += char(0xE0 | (cp >> 12));
        out += char(0x80 | ((cp >> 6) & 0x3F));
        out += char(0x80 | (cp & 0x3F));
      }
    }

    // Latin-1 to plain letters (e.g. é -> e, ß -> ss); empty if unavailable.
    std::string Plain(uint32_t cp)
    {
      static const char *const kUpper = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYPs"; // U+00C0..U+00DF
      static const char *const kLower = "aaaaaaaceeeeiiiidnooooo/ouuuuypy"; // U+00E0..U+00FF

      // German umlauts: AE / OE / UE
      if (cp == 0xC4 || cp == 0xC6)
        return "AE";

      if (cp == 0xD6)
        return "OE";

      if (cp == 0xDC)
        return "UE";

      if (cp == 0xE4)
        return "ae";

      if (cp == 0xF6)
        return "oe";

      if (cp == 0xFC)
        return "ue";

      if (cp == 0xE6)
        return "ae";

      if (cp == 0xDF)
        return "ss";

      if (cp == 0x152)
        return "OE";

      if (cp == 0x153)
        return "oe";

      if (cp == 0xBF || cp == 0xA1)
        return "";

      if (cp >= 0xC0 && cp <= 0xDE && cp != 0xD7)
        return std::string(1, kUpper[cp - 0xC0]);

      if (cp >= 0xE0 && cp <= 0xFF && cp != 0xF7)
        return std::string(1, kLower[cp - 0xE0]);

      if (cp == 0x2019)
        return "'";

      return {};
    }

    uint32_t Upper(uint32_t cp)
    {
      if (cp >= 'a' && cp <= 'z')
        return cp - 32;

      if (cp >= 0xE0 && cp <= 0xFE && cp != 0xF7)
        return cp - 32;

      return cp;
    }
  }

  std::string Tr(std::string_view english)
  {
    const int column = Column();

    if (column < 0)
      return std::string(english);

    // Translate both parts of "<text> (RESTART)"
    constexpr std::string_view kRestart = " (RESTART)";

    if (english.size() > kRestart.size() && english.ends_with(kRestart))
      return Tr(english.substr(0, english.size() - kRestart.size())) + " (" + Tr("RESTART") + ")";

    // Translate touch legends ("= <text>") and toggles ("<label>: <value>")
    if (english.starts_with("= "))
      return "= " + Tr(english.substr(2));

    if (const size_t colon = english.find(": "); colon != std::string_view::npos && colon > 0 && english.size() < 40)
      return Tr(english.substr(0, colon)) + ": " + Tr(english.substr(colon + 2));

    const auto &index = Index();
    const auto it = index.find(english);

    if (it == index.end())
      return std::string(english);

    const Entry &e = *it->second;
    const char *const columns[4] = {e.fr, e.de, e.es, e.it};
    return columns[column];
  }

  void OnSceneFile(const std::string &name, uint32_t buffer)
  {
    // <stem>_<xx>.dat
    if (!buffer || name.size() < 8 || !name.ends_with(".dat") || name[name.size() - 7] != '_')
      return;

    std::lock_guard lock(g_fonts.mutex);
    const std::string stem = name.substr(0, name.size() - 7);

    if (!g_fonts.glyphs.count(stem))
      g_fonts.files[stem] = buffer;

    g_fonts.file_names[stem] = name.substr(0, name.size() - 4);
  }

  void OnGpuFile(const std::string &name, uint32_t buffer)
  {
    if (!buffer || name.size() < 5 || !name.ends_with(".gpu"))
      return;

    std::lock_guard lock(g_fonts.mutex);
    g_fonts.gpu_files[name.substr(0, name.size() - 4)] = buffer;
  }

  bool FontKnown(uint8_t *base, std::string_view stem, uint32_t font)
  {
    if (!base)
      base = GuestBase();

    std::lock_guard lock(g_fonts.mutex);
    return Glyphs(base, stem, font) != nullptr;
  }

  bool HasChar(uint8_t *base, std::string_view stem, uint32_t font, uint32_t cp)
  {
    if (!base)
      base = GuestBase();

    if (!base)
      return true;

    std::lock_guard lock(g_fonts.mutex);
    const std::set<uint32_t> *glyphs = Glyphs(base, stem, font);
    return !glyphs || glyphs->count(cp) != 0;
  }

  std::string Fit(uint8_t *base, const std::string &text, std::string_view stem, uint32_t font)
  {
    if (!base)
      base = GuestBase();

    if (!base)
      return text;

    std::lock_guard lock(g_fonts.mutex);
    const std::set<uint32_t> *glyphs = Glyphs(base, stem, font);

    if (!glyphs)
      return text;

    auto has = [&](uint32_t cp)
    { return cp == ' ' || glyphs->count(cp) != 0; };

    std::string out;

    for (size_t i = 0; i < text.size();)
    {
      const uint32_t cp = NextCodePoint(text, i);

      if (has(cp))
      {
        AppendUtf8(out, cp);
        continue;
      }

      if (has(Upper(cp)))
      {
        AppendUtf8(out, Upper(cp));
        continue;
      }

      // Replace missing accented glyphs with plain or uppercase letters
      const std::string plain = Plain(cp);
      bool ok = !plain.empty();

      for (char c : plain)
        ok = ok && (has(uint8_t(c)) || has(Upper(uint8_t(c))));

      if (ok)
      {
        for (char c : plain)
          AppendUtf8(out, has(uint8_t(c)) ? uint32_t(uint8_t(c)) : Upper(uint8_t(c)));
      }
    }

    // Trim and collapse spaces left by dropped characters
    std::string clean;

    for (char c : out)
    {
      if (c == ' ' && (clean.empty() || clean.back() == ' '))
        continue;

      clean += c;
    }

    while (!clean.empty() && clean.back() == ' ')
      clean.pop_back();

    return clean.empty() ? text : clean;
  }

  bool ReadFontAtlas(uint8_t *base, std::string_view stem, uint32_t font, FontAtlas &out, std::string *why)
  {
    if (!base)
      base = GuestBase();

    std::lock_guard lock(g_fonts.mutex);
    const auto file = g_fonts.files.find(stem);

    if (file == g_fonts.files.end())
    {
      if (why)
        *why = "language file not loaded";

      return false;
    }

    uint32_t gpu = 0;

    if (const auto n = g_fonts.file_names.find(stem); n != g_fonts.file_names.end())
      if (const auto g = g_fonts.gpu_files.find(n->second); g != g_fonts.gpu_files.end())
        gpu = g->second;

    if (ReadAtlas(base, file->second, gpu, font, out))
      return true;

    if (why)
      *why = std::format("{} (file at {:08X}, .gpu at {:08X})", g_atlas_failure, file->second, gpu);

    return false;
  }

  std::string DateTime(int year, int month, int day, int hour, int minute)
  {
    switch (sst::lang::Current())
    {
    case sst::lang::kGerman:
      return std::format("{:02}.{:02}.{}  {:02}:{:02}", day, month, year, hour, minute);

    case sst::lang::kFrench:

    case sst::lang::kSpanish:

    case sst::lang::kItalian:
      return std::format("{:02}/{:02}/{}  {:02}:{:02}", day, month, year, hour, minute);

    default:
    {
      const int h12 = hour % 12 == 0 ? 12 : hour % 12;
      return std::format("{:02}/{:02}/{}  {}:{:02} {}", month, day, year, h12, minute, hour < 12 ? "AM" : "PM");
    }
    }
  }
}