/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * Ratchet & Clank on the Xbox: what the game says about memory cards, said about the hard disk the
 * saves are on, in the five languages of the PAL disc, and the buttons' names; and the menus'
 * buttons, in the prompts and on the pad: X says yes in place of Circle, and B goes back as Y does.
 *
 * rac1_xbox_text answers msg_string (options.c) and the help window (texts.c) by the message's id.
 * The sentences are the port's. The font has the accented letters at codes of its own (0x80 up);
 * they are written here as UTF-8 and turned into the font's as a text is put into game memory.
 */
#include <string.h>

#include "rac1.h"
#include "xbox_texts.h"

#if defined(OPENRAC_XBOX)

#define LANGUAGE OPENRAC_DATA(RAC1_ADDR(0x0015EE88u))
#define GAME_MODE OPENRAC_DATA(RAC1_ADDR(0x0015F6E8u))

enum { ENGLISH, FRENCH, GERMAN, SPANISH, ITALIAN, LANGUAGES };

/* The most bytes of one text in game memory, with its 0. */
#define TEXT_MAX 320u
#define PROMPT_MAX 96u

typedef struct {
    int id;
    const char* text[LANGUAGES];
} message;

#define EN_OFF "Please do not power off console."
#define FR_OFF "Ne pas éteindre la console."
#define GE_OFF "Bitte Konsole nicht ausschalten."
#define SP_OFF "No apagues la consola."
#define IT_OFF "Non spegnere la console."

#define EN_AUTO "Auto-save has been disabled.\n\nUse the save game option to manually save your game and re-enable auto-save."
#define FR_AUTO "La sauvegarde automatique a été désactivée.\n\nUtiliser l'option de sauvegarde pour sauvegarder manuellement la partie et réactiver la sauvegarde automatique."
#define GE_AUTO "Automatische Datenspeicherung unterbrochen.\n\nSpeichere dein Spiel manuell im Speicher-Menü und reaktiviere automatische Datenspeicherung."
#define SP_AUTO "Se ha desactivado el autoguardado.\n\nUsa la opción Guardar partida para guardar manualmente la partida y reactiva el autoguardado."
#define IT_AUTO "Il salvataggio automatico è stato disattivato.\n\nUsa le opzioni di salvataggio per salvare manualmente la partita e riattivare il salvataggio automatico."

#define EN_NONE "The hard disk is not available.\n\nYou will not be able to save game data."
#define FR_NONE "Le disque dur n'est pas disponible.\n\nLes données du jeu ne pourront pas être sauvegardées."
#define GE_NONE "Die Festplatte ist nicht verfügbar.\n\nDeine Spieldaten können nicht gespeichert werden."
#define SP_NONE "El disco duro no está disponible.\n\nNo podrás guardar datos de partidas."
#define IT_NONE "Il disco rigido non è disponibile.\n\nI dati di gioco non saranno salvati."

#define EN_BARE "The hard disk is not ready for saved games."
#define FR_BARE "Le disque dur n'est pas prêt pour les sauvegardes."
#define GE_BARE "Die Festplatte ist nicht für Spielstände bereit."
#define SP_BARE "El disco duro no está preparado para guardar partidas."
#define IT_BARE "Il disco rigido non è pronto per i salvataggi."

/* The messages about the memory card, by their ids in the game's table. */
static const message k_messages[] = {
    {0x4E2B, /* the save icon explained */
     {"When this icon appears, your progress is being saved.\n\nWhile this icon is on screen, do not turn off the power.",
      "Lorsque cette icone apparaît, ta progression est sauvegardée.\n\nTant qu'elle reste affichée à l'écran, tu ne dois pas éteindre la console.",
      "Erscheint dieses Symbol, wird dein Spielstand gespeichert.\n\nSchalte die Konsole nicht aus, solange dieses Symbol erscheint.",
      "Cuando aparezca este icono, se estarán almacenando tus avances.\n\nMientras este icono esté en la pantalla, no apagues la consola.",
      "Quando appare questa icona, significa che i tuoi dati di gioco stanno per essere salvati.\n\nQuando l'icona appare sullo schermo non spegnere la console."}},
    {0x4FA6, /* the card was taken out */
     {"The hard disk is no longer available.\n\n" EN_AUTO,
      "Le disque dur n'est plus disponible.\n\n" FR_AUTO,
      "Die Festplatte ist nicht mehr verfügbar.\n\n" GE_AUTO,
      "El disco duro ya no está disponible.\n\n" SP_AUTO,
      "Il disco rigido non è più disponibile.\n\n" IT_AUTO}},
    {0x4FA7, /* put in one with saves */
     {"There is no Ratchet and Clank game data on the hard disk.",
      "Le disque dur ne contient pas de données du jeu Ratchet et Clank.",
      "Auf der Festplatte sind keine Ratchet und Clank-Spieldaten.",
      "No hay datos de Ratchet y Clank en el disco duro.",
      "Nessun dato di gioco di Ratchet e Clank sul disco rigido."}},
    {0x4FA9, /* full */
     {"Insufficient space on the hard disk.\n\nRatchet and Clank requires 350 KB to save.\n\nPlease free some space or you will not be able to save game data.",
      "Espace insuffisant sur le disque dur.\n\nRatchet et Clank requiert 350 Ko.\n\nLibérez de l'espace, sinon les données du jeu ne pourront pas être sauvegardées.",
      "Auf der Festplatte ist nicht ausreichend Platz.\n\nRatchet und Clank benötigt 350 KB zum Speichern.\n\nBitte schaffe Platz, sonst können deine Spieldaten nicht gespeichert werden.",
      "El disco duro está lleno.\n\nRatchet y Clank necesita 350 KB.\n\nLibera espacio o no podrás guardar datos de partidas.",
      "Spazio insufficiente sul disco rigido.\n\nRatchet e Clank richiede 350 KB di spazio libero per salvare."}},
    {0x4FAB, /* none; go on? */
     {EN_NONE "\n\nContinue anyway?",
      FR_NONE "\n\nContinuer quand même ?",
      GE_NONE "\n\nTrotzdem fortfahren?",
      SP_NONE "\n\n¿Deseas continuar de todas formas?",
      IT_NONE "\n\nVuoi continuare ugualmente?"}},
    {0x4FAC, {EN_NONE, FR_NONE, GE_NONE, SP_NONE, IT_NONE}},
    {0x4FAD, /* no save file; make one? */
     {"No Ratchet and Clank save data on the hard disk.\n\nWould you like to create a Ratchet and Clank save file?",
      "Pas de données Ratchet et Clank sauvegardées sur le disque dur.\n\nCréer un fichier de sauvegarde Ratchet et Clank ?",
      "Keine Ratchet und Clank-Speicherdaten auf der Festplatte.\n\nMöchtest du eine Speicherdatei für Ratchet und Clank erstellen?",
      "No hay archivos de Ratchet y Clank en el disco duro.\n\n¿Deseas crear un archivo de juego de Ratchet y Clank?",
      "Nessun dato di gioco di Ratchet e Clank sul disco rigido.\n\nVuoi creare un file di salvataggio di Ratchet e Clank?"}},
    {0x4FAE, /* no save file made */
     {"No Ratchet and Clank save data on the hard disk.\n\nIf you do not create a save file then you will not be able to save game data.",
      "Pas de données Ratchet et Clank sauvegardées sur le disque dur.\n\nLes données du jeu ne pourront pas être sauvegardées.",
      "Keine Ratchet und Clank-Speicherdaten auf der Festplatte.\n\nDeine Spieldaten können nicht gespeichert werden.",
      "No hay archivos de Ratchet y Clank en el disco duro.\n\nNo podrás guardar datos de partidas.",
      "Nessun dato di gioco di Ratchet e Clank sul disco rigido.\n\nI dati di gioco non saranno salvati."}},
    {0x4FAF, /* unformatted; format? The port's disk always is: these are for completeness. */
     {EN_BARE "\n\nPrepare it now?",
      FR_BARE "\n\nLe préparer maintenant ?",
      GE_BARE "\n\nJetzt vorbereiten?",
      SP_BARE "\n\n¿Deseas prepararlo ahora?",
      IT_BARE "\n\nVuoi prepararlo ora?"}},
    {0x4FB0, {EN_BARE, FR_BARE, GE_BARE, SP_BARE, IT_BARE}},
    {0x4FB1,
     {EN_BARE "\n\nContinue anyway?",
      FR_BARE "\n\nContinuer quand même ?",
      GE_BARE "\n\nTrotzdem fortfahren?",
      SP_BARE "\n\n¿Deseas continuar de todas formas?",
      IT_BARE "\n\nVuoi continuare ugualmente?"}},
    {0x4FB2, /* a save is there; write over it? */
     {"A Ratchet and Clank save game already exists on the hard disk.\n\nDo you wish to overwrite this?",
      "Une partie sauvegardée de Ratchet et Clank existe déjà sur le disque dur.\n\nL'écraser ?",
      "Es existiert bereits ein gespeichertes Ratchet und Clank-Spiel auf der Festplatte.\n\nMöchtest du dieses überschreiben?",
      "Ya existe una partida guardada de Ratchet y Clank en el disco duro.\n\n¿Deseas sobrescribir esto?",
      "Il disco rigido contiene già un file di salvataggio di Ratchet e Clank.\n\nVuoi sovrascriverlo?"}},
    {0x4FB4, /* another card */
     {"Auto-save failed.\n\nThe saved games on the hard disk have changed.",
      "La sauvegarde automatique a échoué.\n\nLes sauvegardes du disque dur ont changé.",
      "Automatische Datenspeicherung gescheitert.\n\nDie Spielstände auf der Festplatte wurden verändert.",
      "Error en el autoguardado.\n\nLas partidas guardadas del disco duro han cambiado.",
      "Salvataggio automatico non riuscito.\n\nI salvataggi sul disco rigido sono cambiati."}},
    {0x4FB5,
     {"Saving Data.\n\n" EN_OFF, "Sauvegarde des données en cours.\n\n" FR_OFF, "Speichervorgang.\n\n" GE_OFF,
      "Guardando datos.\n\n" SP_OFF, "Salvataggio in corso...\n\n" IT_OFF}},
    {0x4FB6,
     {"Loading Data.\n\n" EN_OFF, "Chargement en cours.\n\n" FR_OFF, "Ladevorgang.\n\n" GE_OFF,
      "Cargando datos.\n\n" SP_OFF, "Caricamento dati in corso...\n\n" IT_OFF}},
    {0x4FB7,
     {"Preparing Hard Disk\n\n" EN_OFF, "Préparation du disque dur\n\n" FR_OFF, "Festplatte wird vorbereitet\n\n" GE_OFF,
      "Preparando el disco duro.\n\n" SP_OFF, "Preparazione del disco rigido\n\n" IT_OFF}},
    {0x4FB8,
     {"Creating Save Game File\n\n" EN_OFF, "Création du fichier de sauvegarde en cours\n\n" FR_OFF,
      "Speicherdatei erstellen\n\n" GE_OFF, "Creando partida guardada.\n\n" SP_OFF,
      "Creazione del file di salvataggio\n\n" IT_OFF}},
    {0x4FB9,
     {"Checking Hard Disk\n\n" EN_OFF, "Vérification du disque dur\n\n" FR_OFF, "Festplatte wird überprüft.\n\n" GE_OFF,
      "Comprobando el disco duro.\n\n" SP_OFF, "Controllo disco rigido in corso...\n\n" IT_OFF}},
    {0x4FBA,
     {"Hard disk could not be prepared! Please try again.", "Échec de la préparation du disque dur ! Réessayer.",
      "Vorbereitung fehlgeschlagen! Bitte nochmal versuchen.", "¡Error al preparar el disco duro! Prueba de nuevo.",
      "Preparazione fallita! Riprova."}},
    {0x4FBB,
     {"Load failed! Please check the hard disk and try again.", "Échec du chargement ! Vérifier le disque dur et réessayer.",
      "Ladevorgang fehlgeschlagen! Bitte Festplatte überprüfen und nochmal versuchen.",
      "¡Error al cargar! Comprueba el disco duro y prueba de nuevo.",
      "Caricamento fallito! Controlla il disco rigido e riprova."}},
    {0x4FBC,
     {"Save failed! Please check the hard disk and try again.", "Échec de la sauvegarde ! Vérifier le disque dur et réessayer.",
      "Speichervorgang fehlgeschlagen! Bitte Festplatte überprüfen und nochmal versuchen.",
      "¡Error al guardar! Comprueba el disco duro y prueba de nuevo.",
      "Salvataggio fallito! Controlla il disco rigido e riprova."}},
    {0x4FBD,
     {"Save failed! Please check the hard disk and try again.\n\n" EN_AUTO,
      "Échec de la sauvegarde ! Vérifier le disque dur et réessayer.\n\n" FR_AUTO,
      "Speichervorgang fehlgeschlagen! Bitte Festplatte überprüfen und nochmal versuchen.\n\n" GE_AUTO,
      "¡Error al guardar! Comprueba el disco duro y prueba de nuevo.\n\n" SP_AUTO,
      "Salvataggio fallito! Controlla il disco rigido e riprova.\n\n" IT_AUTO}},
    {0x4FC1,
     {"Reading Hard Disk", "Lecture du disque dur en cours", "Festplatte wird gelesen.", "Leyendo el disco duro",
      "Lettura disco rigido in corso..."}},
    /* The buttons' names in words. */
    {0x4E35, /* circle */
     {"the B button", "la touche B", "die B-Taste", "el botón B", "il tasto B"}},
    {0x4E36, /* square */
     {"the X button", "la touche X", "die X-Taste", "el botón X", "il tasto X"}},
    {0x4E37, /* cross */
     {"the A button", "la touche A", "die A-Taste", "el botón A", "il tasto A"}},
    {0x4E38, /* triangle */
     {"the Y button", "la touche Y", "die Y-Taste", "el botón Y", "il tasto Y"}},
    {0x4E39, /* R1 */
     {"the right trigger", "la gachette droite", "die rechte Schultertaste", "el gatillo derecho", "il grilletto destro"}},
    {0x4E3C, /* L2 */
     {"the Black button", "la touche noire", "die schwarze Taste", "el botón negro", "il tasto nero"}},
    {0x4E3B, /* L1 */
     {"the left trigger", "la gachette gauche", "die linke Schultertaste", "el gatillo izquierdo", "il grilletto sinistro"}},
    {0x4E3A, /* R2 */
     {"the White button", "la touche blanche", "die weisse Taste", "el botón blanco", "il tasto bianco"}},
    {0x4E3D, /* Select */
     {"the BACK button", "la touche BACK", "die BACK-Taste", "el botón BACK", "il tasto BACK"}},
    {0x7DD, /* the map (as the help desk says it, tools/helpdesk) */
     {"Press the BACK button to bring up the map.  This may help you locate where you are.",
      "Appuie sur la touche BACK pour afficher la carte. Celle-ci t'aidera à te repérer.",
      "Drücke die BACK-Taste, um die Karte aufzurufen. So findest du dich leichter zurecht.",
      "Pulsa el botón BACK para que aparezca el mapa. Esto te puede ayudar a localizar tu posición.",
      "Premi il tasto BACK per attivare la mappa. Con questa saprai sempre dove ti trovi."}},
    {0x7A01, /* the widescreen row of the Video page (xbox/game/wide.c) */
     {"Widescreen", "Écran 16:9", "Breitbild", "Pantalla 16:9", "Schermo 16:9"}},
    {0x7A02, /* the Controls page of the pause menu's Options (xbox/game/controls.c) */
     {"Vibration", "Vibration", "Vibration", "Vibración", "Vibrazione"}},
    {0x7A03, /* its hint */
     {"Turn controller vibration on and off", "Activer ou désactiver la vibration de la manette",
      "Controller-Vibration ein- und ausschalten", "Activar y desactivar la vibración del mando",
      "Attiva e disattiva la vibrazione del controller"}},
    {0x5219, /* the Sound page's third row: stereo or mono, and 5.1 here (xbox/game/sound_page.c) */
     {"Speakers", "Haut-parleurs", "Lautsprecher", "Altavoces", "Altoparlanti"}},
    {RAC1_XBOX_5_1, {"5.1 SURROUND", "5.1 SURROUND", "5.1 SURROUND", "5.1 SURROUND", "5.1 SURROUND"}},
    {RAC1_XBOX_5_1_OFF, /* the console's own Dolby Digital setting is off */
     {"5.1 (NO DOLBY)", "5.1 (SANS DOLBY)", "5.1 (KEIN DOLBY)", "5.1 (SIN DOLBY)", "5.1 (NO DOLBY)"}},
    {0x52EB, /* the quick switch's option */
     {"Double-tap Y", "Appuyer deux fois sur Y", "Y zweimal drücken", "Pulsar dos veces Y", "Premi due volte Y"}},
};
#define MESSAGES (sizeof(k_messages) / sizeof(k_messages[0]))

/* The buttons in the game's texts: the Xbox's B, X and Y (gfx/icons.h draws them so). */
#define CIRCLE 0x11
#define TRIANGLE 0x12
#define SQUARE 0x13

/* The menus' prompts whose button is another here. Circle, which says yes, is Square (X); and
 * Triangle, which goes back, is Circle (B), though Triangle still does it too. */
static const struct {
    int id;
    unsigned char from, to;
} k_prompts[] = {
    {0x4EEF, CIRCLE, SQUARE},   /* play the infobot */
    {0x508B, CIRCLE, SQUARE},   /* previous */
    {0x5189, CIRCLE, SQUARE},   /* a new game with the weapons */
    {0x5237, CIRCLE, SQUARE},   /* go on without saving */
    {0x524E, CIRCLE, SQUARE},   /* continue */
    {0x5251, CIRCLE, SQUARE},   /* no */
    {0x5254, CIRCLE, SQUARE},   /* yes */
    {0x4EE0, TRIANGLE, CIRCLE}, /* exit */
    {0x4FA8, TRIANGLE, CIRCLE}, /* go back? */
    {0x5238, TRIANGLE, CIRCLE}, /* back */
    {0x5250, TRIANGLE, CIRCLE}, /* no */
};
#define PROMPTS (sizeof(k_prompts) / sizeof(k_prompts[0]))

/* The font's code of a letter past ASCII. */
static unsigned char font_code(unsigned letter) {
    static const struct {
        unsigned short letter;
        unsigned char code;
    } codes[] = {
        {0xC9, 0x88}, {0xE0, 0x85}, {0xE1, 0x84}, {0xE4, 0x87}, {0xE8, 0x8D}, {0xE9, 0x8C}, {0xEA, 0x8E},
        {0xED, 0x94}, {0xEE, 0x96}, {0xF3, 0x9C}, {0xF6, 0x9F}, {0xFC, 0xA7}, {0xBF, 0xAF}, {0xA1, 0xAE},
    };
    unsigned i;

    for (i = 0; i < sizeof(codes) / sizeof(codes[0]); ++i) {
        if (codes[i].letter == letter) {
            return codes[i].code;
        }
    }

    /* A letter the font's code is not known of goes without its accent. */
    return letter == 0xF9 ? 'u' : '?';
}

/* `from` (UTF-8) into game memory at `to`, a new line as the font's 1. */
static void put_text(gaddr to, const char* from) {
    unsigned char* out = (unsigned char*)G(to);
    unsigned n = 0;

    while (*from != '\0' && n + 1 < TEXT_MAX) {
        const unsigned char c = (unsigned char)*from++;

        if (c == '\n') {
            out[n++] = 1;
        } else if (c < 0x80) {
            out[n++] = c;
        } else {
            out[n++] = font_code((c & 0x1Fu) << 6 | ((unsigned char)*from & 0x3Fu));
            ++from;
        }
    }

    out[n] = 0;
}

/* The game's language number as a column of the table (0 and 1 are both English). */
static int column(void) {
    const int language = GREF(int, LANGUAGE);

    return language >= 2 && language <= 5 ? language - 1 : ENGLISH;
}

static int g_stereo_says;

void rac1_xbox_stereo_says(int id) { g_stereo_says = id; }

gaddr rac1_xbox_text(int id) {
    static gaddr kept[MESSAGES];
    static int kept_column[MESSAGES];
    unsigned i;

    if (id == 0x521B && g_stereo_says != 0) {
        id = g_stereo_says;
    }

    for (i = 0; i < MESSAGES; ++i) {
        const int now = column();

        if (k_messages[i].id != id) {
            continue;
        }
        if (kept[i] == 0) {
            kept[i] = openrac_guest_static(TEXT_MAX);
            kept_column[i] = -1;
        }
        if (kept_column[i] != now) {
            kept_column[i] = now;
            put_text(kept[i], k_messages[i].text[now]);
        }
        return kept[i];
    }

    return 0;
}

/* The game's messages that name a button in words: the words changed, the rest as it is. In the
 * font's codes, the first of a pair found in a text is the one changed; every text is gone through
 * once for each pair. */
static const int k_worded[] = {0x5,    0x3E8,  0x3EA,  0x3EF,  0xBBC,  0x1393, 0x138E,
                               0x2B00, 0x4650, 0x4651, 0x4E2E, 0x4EED, 0x4F76};
#define WORDED (sizeof(k_worded) / sizeof(k_worded[0]))
#define WORDED_MAX 480u
static const char* const k_words[][2] = {
    {" or the R3 button", ""},
    {" ou sur la touche R3", ""},
    {" oder durch Drücken der R3-Taste", ""},
    {" o pulsa el botón R3", ""},
    {" o il tasto R3", ""},
    {"SELECT", "BACK"},
    {"the  square button", "\x13"},
    {"der R1-Taste", "von \x15"},
    {"der L1-Taste", "\x14"},
    {"sur R1 ", "sur \x15 "},
};
#define WORDS (sizeof(k_words) / sizeof(k_words[0]))

/* `from`, UTF-8, in the font's codes at `out` (`room` bytes). Returns its length. */
static unsigned in_font(unsigned char* out, unsigned room, const char* from) {
    unsigned n = 0;

    while (*from != '\0' && n + 1 < room) {
        const unsigned char c = (unsigned char)*from++;

        out[n++] = c < 0x80 ? c : font_code((c & 0x1Fu) << 6 | ((unsigned char)*from & 0x3Fu));
        from += c >= 0x80;
    }
    out[n] = 0;
    return n;
}

/* The game's `text`, its button words changed, at `to`. Returns whether there were any. */
static int put_worded(gaddr to, gaddr text) {
    char* out = (char*)G(to);
    int changed = 0;
    unsigned i;

    strncpy(out, (const char*)G(text), WORDED_MAX - 1);
    out[WORDED_MAX - 1] = 0;
    for (i = 0; i < WORDS; ++i) {
        unsigned char from[48], with[48];
        const unsigned cut = in_font(from, sizeof from, k_words[i][0]);
        const unsigned put = in_font(with, sizeof with, k_words[i][1]);
        char* at = strstr(out, (const char*)from);

        if (at != NULL && strlen(out) - cut + put < WORDED_MAX) {
            memmove(at + put, at + cut, strlen(at + cut) + 1);
            memcpy(at, with, put);
            changed = 1;
        }
    }

    return changed;
}

static gaddr worded(int id, gaddr text) {
    static gaddr kept[WORDED];
    static int kept_column[WORDED];
    unsigned i;

    for (i = 0; i < WORDED; ++i) {
        const int now = column();

        if (k_worded[i] != id || text == 0) {
            continue;
        }
        if (kept[i] == 0) {
            kept[i] = openrac_guest_static(WORDED_MAX);
            kept_column[i] = -1;
        }
        /* The help window keeps the text it is given in the game's own table: ours comes back.
         * One with none of the words is given back as it is and not kept: on a planet without
         * the message the game answers with another ("This message does not exist"). */
        if (text != kept[i] && kept_column[i] != now) {
            if (!put_worded(kept[i], text)) {
                return text;
            }
            kept_column[i] = now;
        }
        return kept[i];
    }

    return text;
}

gaddr rac1_xbox_prompt(int id, gaddr text) {
    static gaddr kept[PROMPTS];
    unsigned i;

    for (i = 0; i < PROMPTS; ++i) {
        unsigned char* out;
        const unsigned char* in;
        unsigned n = 0;

        if (k_prompts[i].id != id) {
            continue;
        }
        in = (const unsigned char*)G(text);
        if (text == 0 || in[0] != k_prompts[i].from) {
            return text;
        }
        if (kept[i] == 0) {
            kept[i] = openrac_guest_static(PROMPT_MAX);
        }
        out = (unsigned char*)G(kept[i]);
        for (; in[n] != 0 && n + 1 < PROMPT_MAX; ++n) {
            out[n] = in[n];
        }
        out[n] = 0;
        out[0] = k_prompts[i].to;
        return kept[i];
    }

    return worded(id, text);
}

/* The report's face buttons (pad_report.h): bits of its second byte, 0 pressed, and where their
 * pressures are. */
#define REPORT_TRIANGLE 0x10u
#define REPORT_CIRCLE 0x20u
#define REPORT_SQUARE 0x80u
#define REPORT_TRIANGLE_PRESSURE 10
#define REPORT_CIRCLE_PRESSURE 11
#define REPORT_SQUARE_PRESSURE 13

void rac1_xbox_menu_buttons(uint8_t* report) {
    static int in_menu;
    const uint8_t buttons = report[1];

    /* The paused menus, the message boxes and the vendor. Changed only with both buttons up, so
     * the press that closes a menu is not another button's in the game. */
    if ((buttons & REPORT_CIRCLE) && (buttons & REPORT_SQUARE)) {
        const int mode = GREF(int, GAME_MODE);

        in_menu = mode >= 3 && mode <= 5;
    }

    /* X (Square) is the menus' Circle there, B (Circle) their Triangle, as Y is. */
    if (in_menu) {
        report[1] |= REPORT_CIRCLE | REPORT_SQUARE;
        if (!(buttons & REPORT_CIRCLE)) {
            report[1] &= (uint8_t)~REPORT_TRIANGLE;
            report[REPORT_TRIANGLE_PRESSURE] = report[REPORT_CIRCLE_PRESSURE];
        }
        if (!(buttons & REPORT_SQUARE)) {
            report[1] &= (uint8_t)~REPORT_CIRCLE;
        }
        report[REPORT_CIRCLE_PRESSURE] = report[REPORT_SQUARE_PRESSURE];
        report[REPORT_SQUARE_PRESSURE] = 0;
    }
}

#endif
