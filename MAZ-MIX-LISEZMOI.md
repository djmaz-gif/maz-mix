# MaZ Mix

Logiciel DJ de MGA Création (nom provisoire), pensé pour la Pioneer DJM-S11,
les vinyles timecode Serato et MWM Phase. Il va avec **MaZ Tri**, qui prépare
les morceaux (genres, cues, BPM, clé, stems).

MaZ Mix est basé sur **Mixxx** (https://mixxx.org), logiciel DJ libre sous
licence GPL v2 ou ultérieure. MaZ Mix est donc lui aussi libre et gratuit, et
son code source reste public. Mixxx est une marque déposée de Mixxx e.V. :
MaZ Mix n'est ni produit ni approuvé par Mixxx e.V. L'habillage « MaZ » est
dérivé de LateNight (Mixxx team, CC BY-SA 3.0) et reste sous cette licence.
Polices Barlow et Barlow Condensed : SIL Open Font License.

## Ce qui change par rapport à Mixxx

- Nom, icône et dossier de réglages à part (Mac : `~/Library/Application Support/MaZ Mix`)
- Habillage « MaZ » par défaut, style club : une platine de chaque côté, ondes
  verticales au centre, console, bibliothèque en bas
- Tampon audio d'environ 5 ms par défaut sur Mac, pour le scratch
- Mapping **Pioneer DJM-S11** façon Serato : `res/controllers/Pioneer-DJM-S11-MaZ.*`
- Fabrication automatique Mac (Apple Silicon et Intel) et Windows : `.github/workflows/maz-mix.yml`

## Fabriquer le logiciel

Sur GitHub : onglet **Actions** > **MaZ Mix - fabrication** > **Run workflow**.
Compte 1 h à 1 h 30. Les fichiers prêts à installer (.dmg pour Mac, .msi pour
Windows) apparaissent en bas de la page, dans **Artifacts**.

## Installer sur Mac

1. Ouvre le .dmg et glisse MaZ Mix dans Applications.
2. Premier lancement : Réglages Système > Confidentialité et sécurité >
   « Ouvrir quand même » (l'appli n'est pas signée par Apple).
   Si macOS dit qu'elle est « endommagée » : dans le Terminal,
   `xattr -dr com.apple.quarantine "/Applications/MaZ Mix.app"`

## Régler la DJM-S11

1. Installe le pilote et le **DJM-S11 Setting Utility** depuis le site Pioneer DJ.
2. Branche le Mac sur le port **USB A** (ou B) de la table, et mets les sélecteurs
   de source des voies sur **USB A** (ou B).
3. Dans le Setting Utility, règle les sorties USB 1/2 et 3/4 (vers l'ordinateur)
   sur **PHONO / CONTROL TONE** pour des platines, ou **CD** pour des platines CD.
4. Dans MaZ Mix : **Préférences > Matériel son**
   - Système audio : **CoreAudio**, carte : **DJM-S11**
   - Sorties : **Platine 1 → canaux 1-2**, **Platine 2 → canaux 3-4**
   - Entrées : **Contrôle vinyle 1 → canaux 1-2**, **Contrôle vinyle 2 → canaux 3-4**
   (à confirmer au premier essai : si une platine n'entend rien, inverse les canaux)
   - Tampon audio : **5 ms**. Si tu avais déjà réglé MaZ Mix, change-le à la main.
     Si le son craque, passe à 10 ms.
5. **Préférences > Contrôleurs > DJM-S11** : choisis le mapping
   **Pioneer DJM-S11 (MaZ Mix)** et coche « Activé ».

La table mixe le son elle-même : faders, EQ, filtres, crossfader et Beat FX
restent dans la DJM-S11, comme avec Serato.

## Vinyles timecode Serato

**Préférences > Contrôle vinyle** :
- Type de vinyle : **Serato CV02** (vinyles Serato Control Vinyl) pour les deux platines
- Mode : **Absolu** pour commencer (les cues ne sautent pas), **Relatif** pour le scratch
- Active le contrôle vinyle sur chaque platine (bouton dans l'interface ou raccourci)

## MWM Phase

Phase remplace les vinyles timecode : le récepteur Phase sort lui-même un signal
timecode, branché dans les entrées PHONO / LINE de la table.
- Dans MWM Connect, si le choix du timecode est proposé, choisis **Serato**.
- Dans MaZ Mix, règle le type de vinyle sur **Serato CV02**, comme ci-dessus.
- Le reste du réglage (sorties USB de la table, entrées) est identique.

## Les commandes de la DJM-S11

| Commande | Action |
|---|---|
| BROWSE (tourner) | Parcourir les morceaux |
| SHIFT + BROWSE | Parcourir les crates / dossiers |
| BROWSE (appui) | Passer des crates aux morceaux |
| BACK / SHIFT + BACK | Revenir / bibliothèque plein écran |
| LOAD | Charger le morceau |
| SHIFT + LOAD | Instant double (copie de l'autre platine) |
| 4 BEAT LOOP | Boucle 4 temps (SHIFT : reloop / sortie) |
| LOOP 1/2, LOOP x2 | Boucle divisée / doublée (SHIFT : loop in / loop out) |
| PARAM ◀ ▶ | Saut d'un temps (SHIFT : tonalité -1 / +1) |
| Écran : SYNC, KEY LOCK, BEND, aiguille | Sync, master tempo, pitch bend, recherche (à l'arrêt) |
| Écran Touch MIDI | Tonalité, sync de tonalité, reset tempo, quantize, enregistrement |
| FX1 / FX2 (boutons, LEVEL/DEPTH, leviers) | Effets logiciels de MaZ Mix |

### Les pads

| Mode | Pads 1 à 8 | Avec SHIFT |
|---|---|---|
| HOT CUE | Hot cues 1 à 8 | Effacer le hot cue |
| SHIFT + HOT CUE | Boucles enregistrées 1 à 8 | Effacer |
| ROLL | Loop roll 1/16, 1/8, 1/4, 1/2, 1, 2, 4, 8 temps | - |
| SHIFT + ROLL | **STEMS** : pads 1-4 couper / remettre batterie, basse, mélodie, voix ; pads 5-8 effet rapide sur chaque stem | Pads 1-4 : solo du stem ; pad 5 : tout remettre |
| SLICER | Saut : pads 1-4 en arrière, 5-8 en avant (1, 2, 4, 8 temps) | - |
| SHIFT + SLICER | Tonalité : pads 1-4 +1 à +4 demi-tons, 5-8 -1 à -4 | Tonalité d'origine |
| SAMPLER | Échantillons 1 à 8 (9 à 16 à droite) | Arrêter l'échantillon |
| SHIFT + SAMPLER | **STEMS** (même disposition) | idem |

## Les stems

MaZ Mix joue les fichiers **.stem.mp4** (format Native Instruments) : chaque
morceau y est séparé en 4 (batterie, basse, mélodie, voix), que tu coupes ou
modules avec les pads en mode STEMS.

Pour les fabriquer : dans **MaZ Tri**, sélectionne des morceaux, clic droit >
**Créer les stems pour MaZ Mix**. Un fichier `.stem.mp4` est créé à côté de
chaque original (qui n'est pas modifié), avec les mêmes tags, BPM, clé, cues et
pochette.

## État et retours attendus

Le mapping DJM-S11 a été écrit d'après la liste officielle des messages MIDI
Pioneer, sans la table sous la main : il faut le tester. Note pour chaque bouton
ou pad qui ne fait pas ce qui est écrit ici (et le mode de pads utilisé), et
envoie aussi le journal : **Aide > Ouvrir le dossier des réglages > mixxx.log**.
