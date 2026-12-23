// ============================================================================
// Pioneer DJM-S11 - mapping MaZ Mix (moteur Mixxx)
// MGA Création - écrit avec l'aide de Claude (IA) d'après la liste officielle
// des messages MIDI Pioneer « DJM-S11 List of MIDI message v1.00 ».
// À tester sur le matériel : voir le guide « MaZ Mix - DJM-S11 ».
//
// La DJM-S11 mixe le son elle-même (mode DVS) : volumes, EQ, filtres et
// crossfader restent dans la table. Ce mapping pilote la partie logiciel,
// comme Serato :
//   BROWSE / BACK / LOAD, boucles, PARAM, SHIFT, écran tactile
//   (SYNC, KEY LOCK, BEND, recherche à l'aiguille, page Touch MIDI),
//   effets logiciels FX1 / FX2, et les 8 pads de chaque côté :
//
//   HOT CUE          : 8 hot cues           (SHIFT + pad : effacer)
//   SHIFT + HOT CUE  : 8 boucles enregistrées, pad vide = enregistrer la boucle
//                      (SHIFT + pad : effacer)
//   ROLL             : loop roll 1/16 à 8 temps
//   SHIFT + ROLL     : STEMS - pads 1-4 : couper / remettre batterie, basse,
//                      mélodie, voix ; pads 5-8 : effet rapide sur chaque stem
//                      (SHIFT + pads 1-4 : solo du stem, SHIFT + pad 5 : tout remettre)
//   SLICER           : saut de temps (pads 1-4 en arrière, 5-8 en avant :
//                      1, 2, 4, 8 temps)
//   SHIFT + SLICER   : tonalité (pads 1-4 : +1 à +4 demi-tons, 5-8 : -1 à -4,
//                      SHIFT + pad : tonalité d'origine)
//   SAMPLER          : 8 échantillons, pad vide = charger le morceau choisi
//                      (SHIFT + pad : arrêt)
//   SHIFT + SAMPLER  : STEMS aussi (accès rapide, même disposition)
// ============================================================================

var DJMS11 = {};

// Mettre à true si la table est réglée pour laisser le logiciel mixer le son
// (rare avec la S11) : faders, EQ, filtres et crossfader piloteront alors MaZ Mix.
DJMS11.mixageLogiciel = false;

DJMS11.MODES = {
    HOTCUE: 0, SAVEDLOOP: 1, ROLL: 2, STEMS: 3, SLICER: 4, KEY: 5, SAMPLER: 6, STEMS2: 7,
};
// Notes des boutons de mode (canal de la platine) -> [mode, mode avec SHIFT]
DJMS11.BOUTONS_MODE = {
    0x1B: "HOTCUE", 0x69: "SAVEDLOOP",
    0x1E: "ROLL", 0x6B: "STEMS",
    0x20: "SLICER", 0x6D: "KEY",
    0x22: "SAMPLER", 0x6F: "STEMS2",
};
DJMS11.ROLLS = ["0.0625", "0.125", "0.25", "0.5", "1", "2", "4", "8"];
DJMS11.SAUTS = [1, 2, 4, 8];

// Les boucles Serato sont rangées à part des hot cues : emplacements 9 à 16
DJMS11.PREMIERE_BOUCLE = 9;

DJMS11.shift = false;
DJMS11.mode = {1: "HOTCUE", 2: "HOTCUE"};
DJMS11.connexions = {1: [], 2: []};

// --------------------------------------------------------------------------- utilitaires
DJMS11.platine = function(groupe) {
    var m = groupe.match(/\[Channel(\d)\]/);
    return m ? parseInt(m[1], 10) : 1;
};
DJMS11.canalPads = function(platine) {
    return platine === 1 ? 0x97 : 0x98;
};
DJMS11.canalPlatine = function(platine) {
    return platine === 1 ? 0x90 : 0x91;
};
DJMS11.allumer = function(statut, note, oui) {
    midi.sendShortMsg(statut, note, oui ? 0x7F : 0x00);
};
DJMS11.appui = function(valeur) {
    return valeur > 0;
};

// --------------------------------------------------------------------------- démarrage
DJMS11.init = function(_id, _debug) {
    if (typeof engine.getSetting === "function") {
        DJMS11.mixageLogiciel = !!engine.getSetting("mixageLogiciel");
    }
    // les pads SAMPLER ont besoin de 16 échantillons, même si l'écran en montre moins
    if (engine.getValue("[App]", "num_samplers") < 16) {
        engine.setValue("[App]", "num_samplers", 16);
    }
    DJMS11.ecouterInconnus();
    for (var p = 1; p <= 2; p++) {
        DJMS11.changerMode(p, "HOTCUE");
        engine.makeConnection("[Channel" + p + "]", "sync_enabled", DJMS11.ledSync);
        engine.makeConnection("[Channel" + p + "]", "keylock", DJMS11.ledKeylock);
        engine.makeConnection("[Channel" + p + "]", "loop_enabled", DJMS11.ledBoucle);
    }
    for (var u = 1; u <= 2; u++) {
        for (var e = 1; e <= 3; e++) {
            engine.makeConnection("[EffectRack1_EffectUnit" + u + "_Effect" + e + "]", "enabled", DJMS11.ledEffet);
        }
    }
};

DJMS11.shutdown = function() {
    for (var p = 1; p <= 2; p++) {
        var c = DJMS11.canalPads(p);
        for (var n = 0; n < 16; n++) {
            DJMS11.allumer(c, n, false);
        }
    }
};

// --------------------------------------------------------------------------- navigateur
DJMS11.shiftBouton = function(_canal, _note, valeur) {
    DJMS11.shift = DJMS11.appui(valeur);
};

DJMS11.browseShift = function(_canal, _note, valeur) {
    // SHIFT + BROWSE : on parcourt les crates / dossiers
    var pas = valeur < 0x40 ? valeur : valeur - 0x80;
    engine.setValue("[Playlist]", "SelectPlaylist", pas);
};

DJMS11.charger = function(canal, _note, valeur, _statut, groupe) {
    if (DJMS11.appui(valeur)) {
        engine.setValue(groupe, "LoadSelectedTrack", 1);
    }
};

DJMS11.chargerShift = function(canal, _note, valeur, _statut, groupe) {
    // SHIFT + LOAD : instant double (copie de l'autre platine, au même endroit)
    if (DJMS11.appui(valeur)) {
        var autre = DJMS11.platine(groupe) === 1 ? 2 : 1;
        engine.setValue(groupe, "CloneFromDeck", autre);
    }
};

// --------------------------------------------------------------------------- PARAM
DJMS11.param = function(_canal, note, valeur, _statut, groupe) {
    if (!DJMS11.appui(valeur)) {
        return;
    }
    var droite = (note === 0x2C || note === 0x09);
    var avecShift = (note === 0x01 || note === 0x09);
    if (avecShift) {
        // SHIFT + PARAM : tonalité -1 / +1
        engine.setValue(groupe, droite ? "pitch_up" : "pitch_down", 1);
    } else {
        // PARAM : saut d'un temps en arrière / en avant
        engine.setValue(groupe, droite ? "beatjump_1_forward" : "beatjump_1_backward", 1);
    }
};

// --------------------------------------------------------------------------- modes des pads
DJMS11.boutonMode = function(_canal, note, valeur, _statut, groupe) {
    if (!DJMS11.appui(valeur)) {
        return;
    }
    var mode = DJMS11.BOUTONS_MODE[note];
    if (mode) {
        DJMS11.changerMode(DJMS11.platine(groupe), mode);
    }
};

DJMS11.changerMode = function(p, mode) {
    DJMS11.mode[p] = mode;
    var c = DJMS11.canalPlatine(p);
    // voyants des boutons de mode
    for (var n in DJMS11.BOUTONS_MODE) {
        if (Object.prototype.hasOwnProperty.call(DJMS11.BOUTONS_MODE, n)) {
            var m = DJMS11.BOUTONS_MODE[n];
            DJMS11.allumer(c, parseInt(n, 10), m === mode);
        }
    }
    // on remplace les connexions de voyants des pads
    DJMS11.connexions[p].forEach(function(cx) {
        cx.disconnect();
    });
    DJMS11.connexions[p] = [];
    var g = "[Channel" + p + "]";
    var cp = DJMS11.canalPads(p);
    var i;
    var lier = function(groupe, cle, note, test) {
        var cx = engine.makeConnection(groupe, cle, function(v) {
            DJMS11.allumer(cp, note, test ? test(v) : v > 0);
        });
        if (cx) {
            DJMS11.connexions[p].push(cx);
            cx.trigger();
        }
    };
    for (i = 0; i < 16; i++) {
        DJMS11.allumer(cp, i, false);
    }
    if (mode === "HOTCUE" || mode === "SAVEDLOOP") {
        var decalage = mode === "SAVEDLOOP" ? DJMS11.PREMIERE_BOUCLE : 1;
        for (i = 0; i < 8; i++) {
            lier(g, "hotcue_" + (i + decalage) + "_status", i);
        }
    } else if (mode === "STEMS" || mode === "STEMS2") {
        for (i = 1; i <= 4; i++) {
            var gs = "[Channel" + p + "_Stem" + i + "]";
            lier(gs, "mute", i - 1, function(v) {
                return v === 0;
            });
            lier("[QuickEffectRack1_" + gs + "]", "enabled", i + 3);
        }
    } else if (mode === "SAMPLER") {
        for (i = 1; i <= 8; i++) {
            lier("[Sampler" + ((p - 1) * 8 + i) + "]", "track_loaded", i - 1);
        }
    } else if (mode === "ROLL") {
        for (i = 0; i < 8; i++) {
            lier(g, "beatlooproll_" + DJMS11.ROLLS[i] + "_activate", i);
        }
    }
};

// Certaines tables Pioneer envoient d'autres notes selon le mode des pads, par
// groupes de 16 (8 pads, puis 8 avec SHIFT). Ce tableau suit l'usage des
// contrôleurs Pioneer pour Serato ; à confirmer sur la S11.
DJMS11.BANQUES = {
    1: "ROLL", 2: "SLICER", 3: "SAMPLER", 4: "SAVEDLOOP", 5: "SAVEDLOOP",
};
// Canal MIDI (0-15) des pads -> platine
DJMS11.PADS_PLATINE = {7: 1, 8: 2, 9: 1, 10: 2};

// Notes que le fichier XML ne connaît pas : on les note dans mixxx.log, et on
// joue celles des pads.
DJMS11.messageInconnu = function(statut, note, valeur) {
    console.warn("DJMS11 recu " + statut.toString(16) + " " + note.toString(16) +
        " valeur " + valeur);
    var canal = statut & 0x0F;
    var banque = DJMS11.BANQUES[note >> 4];
    var p = DJMS11.PADS_PLATINE[canal];
    if (!p || !banque || (statut & 0xF0) === 0xB0) {
        return;
    }
    // une note relâchée peut arriver en 0x8n ou en 0x9n avec la valeur 0
    if ((statut & 0xF0) === 0x80) {
        valeur = 0;
    }
    if (DJMS11.mode[p] !== banque) {
        DJMS11.changerMode(p, banque);
    }
    DJMS11.pad(p === 1 ? 7 : 8, note % 16, valeur);
};

DJMS11.ecouterInconnus = function() {
    var ecouter = function(statut, note) {
        midi.makeInputHandler(statut, note, function(_canal, _note, valeur) {
            DJMS11.messageInconnu(statut, note, valeur);
        });
    };
    // pads : notes 0x10 et plus ; changements de mode : canaux 12 à 15
    [0x97, 0x98, 0x99, 0x9A].forEach(function(statut) {
        for (var n = 0x10; n < 0x80; n++) {
            ecouter(statut, n);
            ecouter(statut - 0x10, n);
        }
    });
    [0x9B, 0x9C, 0x9D, 0x9E].forEach(function(statut) {
        for (var n = 0; n < 0x80; n++) {
            ecouter(statut, n);
        }
    });
};

// Tous les pads arrivent ici (notes 0-7, et 8-15 avec SHIFT)
DJMS11.pad = function(canal, note, valeur, _statut, _groupe) {
    var p = canal === 7 ? 1 : 2;  // canaux MIDI 8 et 9 (0-indexés : 7 et 8)
    var g = "[Channel" + p + "]";
    var avecShift = note >= 8;
    var n = note % 8;          // 0..7
    var appui = DJMS11.appui(valeur);
    var mode = DJMS11.mode[p];
    var i;

    if (mode === "HOTCUE") {
        engine.setValue(g, "hotcue_" + (n + 1) + (avecShift ? "_clear" : "_activate"), appui ? 1 : 0);
    } else if (mode === "SAVEDLOOP") {
        // rejoue la boucle du pad, ou en enregistre une ici si le pad est vide
        engine.setValue(g, "hotcue_" + (n + DJMS11.PREMIERE_BOUCLE) +
            (avecShift ? "_clear" : "_activateloop"), appui ? 1 : 0);
    } else if (mode === "ROLL") {
        engine.setValue(g, "beatlooproll_" + DJMS11.ROLLS[n] + "_activate", appui ? 1 : 0);
    } else if (mode === "STEMS" || mode === "STEMS2") {
        if (!appui) {
            return;
        }
        if (avecShift) {
            if (n < 4) {          // solo : on ne garde que ce stem
                for (i = 1; i <= 4; i++) {
                    engine.setValue("[Channel" + p + "_Stem" + i + "]", "mute", i === n + 1 ? 0 : 1);
                }
            } else if (n === 4) { // tout remettre
                for (i = 1; i <= 4; i++) {
                    engine.setValue("[Channel" + p + "_Stem" + i + "]", "mute", 0);
                    engine.setValue("[QuickEffectRack1_[Channel" + p + "_Stem" + i + "]]", "enabled", 0);
                }
            }
        } else if (n < 4) {
            script.toggleControl("[Channel" + p + "_Stem" + (n + 1) + "]", "mute");
        } else {
            script.toggleControl("[QuickEffectRack1_[Channel" + p + "_Stem" + (n - 3) + "]]", "enabled");
        }
    } else if (mode === "SLICER") {
        if (appui) {
            var taille = DJMS11.SAUTS[n % 4];
            engine.setValue(g, "beatjump_" + taille + (n < 4 ? "_backward" : "_forward"), 1);
        }
        DJMS11.allumer(DJMS11.canalPads(p), note, appui);
    } else if (mode === "KEY") {
        if (appui) {
            if (avecShift) {
                engine.setValue(g, "reset_key", 1);
            } else {
                var demi = n < 4 ? n + 1 : -(n - 3);
                // pitch_adjust va de -3 à +3 : au-delà, on passe par la tonalité du fichier
                engine.setValue(g, "reset_key", 1);
                for (i = 0; i < Math.abs(demi); i++) {
                    engine.setValue(g, demi > 0 ? "pitch_up" : "pitch_down", 1);
                }
            }
        }
        DJMS11.allumer(DJMS11.canalPads(p), note, appui);
    } else if (mode === "SAMPLER") {
        var s = "[Sampler" + ((p - 1) * 8 + n + 1) + "]";
        if (appui && !avecShift && !engine.getValue(s, "track_loaded")) {
            // pad vide : on y charge le morceau choisi dans la bibliothèque
            engine.setValue(s, "LoadSelectedTrack", 1);
        } else if (appui) {
            engine.setValue(s, avecShift ? "cue_gotoandstop" : "cue_gotoandplay", 1);
        }
    }
};

// --------------------------------------------------------------------------- écran tactile
DJMS11.aiguille = function(_canal, _note, valeur, _statut, groupe) {
    // recherche à l'aiguille : seulement à l'arrêt, comme Serato (évite les sauts en plein mix)
    if (!engine.getValue(groupe, "play")) {
        engine.setValue(groupe, "playposition", valeur / 127);
    }
};

DJMS11.tempoReset = function(_canal, _note, valeur, _statut, groupe) {
    if (DJMS11.appui(valeur)) {
        engine.setValue(groupe, "rate", 0);
    }
};

DJMS11.synchroOff = function(_canal, _note, valeur, _statut, groupe) {
    if (DJMS11.appui(valeur)) {
        engine.setValue(groupe, "sync_enabled", 0);
    }
};

DJMS11.ledSync = function(v, groupe) {
    var p = DJMS11.platine(groupe);
    DJMS11.allumer(DJMS11.canalPlatine(p), 0x58, v > 0);
};
DJMS11.ledKeylock = function(v, groupe) {
    var p = DJMS11.platine(groupe);
    DJMS11.allumer(DJMS11.canalPlatine(p), 0x1A, v > 0);
    DJMS11.allumer(0x96, p === 1 ? 0x4F : 0x53, v > 0);
};
DJMS11.ledBoucle = function(v, groupe) {
    var p = DJMS11.platine(groupe);
    DJMS11.allumer(DJMS11.canalPlatine(p), 0x14, v > 0);
    DJMS11.allumer(DJMS11.canalPlatine(p), 0x44, v > 0);
};

// --------------------------------------------------------------------------- effets logiciels
DJMS11.ledEffet = function(v, groupe) {
    var m = groupe.match(/EffectUnit(\d)_Effect(\d)/);
    if (!m) {
        return;
    }
    DJMS11.allumer(m[1] === "1" ? 0x94 : 0x95, 0x6F + parseInt(m[2], 10), v > 0);
};

DJMS11.effetBouton = function(canal, note, valeur) {
    if (!DJMS11.appui(valeur)) {
        return;
    }
    var unite = canal === 4 ? 1 : 2;
    var g;
    if (note >= 0x70) {         // FX-1, FX-2, FX-3 : marche / arrêt
        g = "[EffectRack1_EffectUnit" + unite + "_Effect" + (note - 0x6F) + "]";
        script.toggleControl(g, "enabled");
    } else {                    // SHIFT : effet suivant
        g = "[EffectRack1_EffectUnit" + unite + "_Effect" + (note - 0x62) + "]";
        engine.setValue(g, "next_effect", 1);
    }
};

DJMS11.effetNiveau = function(canal, controle, valeur) {
    var unite = canal === 4 ? 1 : 2;
    var e = controle === 0x02 ? 1 : controle === 0x04 ? 2 : 3;
    engine.setParameter("[EffectRack1_EffectUnit" + unite + "_Effect" + e + "]", "meta", valeur / 127);
};

DJMS11.levierEffet = function(canal, _note, valeur) {
    // levier CH1 / CH2 EFFECT : envoie la platine dans l'unité d'effets
    var unite = canal === 4 ? 1 : 2;
    engine.setValue("[EffectRack1_EffectUnit" + unite + "]", "group_[Channel" + unite + "]_enable", valeur > 0 ? 1 : 0);
};

// --------------------------------------------------------------------------- mixage logiciel (option)
DJMS11.mixer = function(canal, controle, valeur, _statut, groupe) {
    if (!DJMS11.mixageLogiciel) {
        return;
    }
    var v = valeur / 127;
    if (canal === 6) {          // section globale
        if (controle === 0x1F) {
            engine.setParameter("[Master]", "crossfader", v);
        }
        return;
    }
    var g = "[Channel" + (canal + 1) + "]";
    if (controle === 0x13) {
        engine.setParameter(g, "volume", v);
    } else if (controle === 0x04) {
        engine.setParameter(g, "pregain", v);
    } else if (controle === 0x07 || controle === 0x0B || controle === 0x0F) {
        var p = controle === 0x07 ? 3 : controle === 0x0B ? 2 : 1;
        engine.setParameter("[EqualizerRack1_" + g + "_Effect1]", "parameter" + p, v);
    } else if (controle === 0x01) {
        engine.setParameter("[QuickEffectRack1_" + g + "]", "super1", v);
    }
};
