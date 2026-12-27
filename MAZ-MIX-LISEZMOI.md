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
| SHIFT + HOT CUE | Boucles enregistrées 1 à 8 (pad vide : enregistre la boucle) | Effacer |
| ROLL | Loop roll 1/16, 1/8, 1/4, 1/2, 1, 2, 4, 8 temps | - |
| SHIFT + ROLL | **STEMS** : pads 1-4 couper / remettre batterie, basse, mélodie, voix ; pads 5-8 effet rapide sur chaque stem | Pads 1-4 : solo du stem ; pad 5 : tout remettre |
| SLICER | Saut : pads 1-4 en arrière, 5-8 en avant (1, 2, 4, 8 temps) | - |
| SHIFT + SLICER | Tonalité : pads 1-4 +1 à +4 demi-tons, 5-8 -1 à -4 | Tonalité d'origine |
| SAMPLER | Échantillons 1 à 8 (9 à 16 à droite) ; pad vide : charge le morceau choisi | Arrêter l'échantillon |
| SHIFT + SAMPLER | **STEMS** (même disposition) | idem |

## Les stems

MaZ Mix joue les fichiers **.stem.mp4** (format Native Instruments) : chaque
morceau y est séparé en 4 (batterie, basse, mélodie, voix), que tu coupes ou
modules avec les pads en mode STEMS.

Pour les fabriquer : dans **MaZ Tri**, sélectionne des morceaux, clic droit >
**Créer les stems pour MaZ Mix**. Un fichier `.stem.mp4` est créé à côté de
chaque original (qui n'est pas modifié), avec les mêmes tags, BPM, clé, cues et
pochette.

## L'automix « Mix DJ »

Glisse tes morceaux dans **Auto DJ**, choisis le mode **Mix DJ** (choisi par
défaut) et active l'Auto DJ. Pour chaque enchaînement, MaZ Mix :

- choisit dans la liste le morceau qui va le mieux avec celui en cours, d'après
  le BPM et la clé (bouton **Ordre DJ**, activé par défaut). Un morceau que tu
  glisses tout en haut de la liste passe toujours en premier. Bouton désactivé,
  la liste est jouée dans l'ordre ;
- règle le tempo du morceau suivant dès qu'il est chargé, avant qu'il démarre,
  avec le Master Tempo (la tonalité ne bouge pas). Aucun morceau n'est changé de
  plus de 4 %. Si ça ne suffit pas, les deux font chacun la moitié du chemin :
  celui qui joue change doucement pendant les 32 temps d'avant. Après le mix,
  retour doucement au tempo d'origine ;
- quitte le morceau en cours avant que sa batterie s'arrête : une fin avec
  seulement une mélodie n'est pas jouée ;
- si le morceau suivant commence par une voix ou une mélodie seule, la pose sur
  la batterie du morceau en cours, et fait tomber le premier kick pile au
  changement ;
- en musique électronique, mesure l'intro du morceau suivant (la batterie faite
  pour mixer) et la fin de la dernière grande partie du morceau en cours. Le mix
  dure autant que l'intro, jusqu'à 128 temps (environ 1 minute). L'intro passe
  sans sa basse sous la dernière grande partie. Quand cette partie se termine,
  les basses s'échangent sur le « 1 », la suite du nouveau morceau arrive, et
  l'ancien s'efface en 32 temps ;
- garde des enchaînements courts pour le funk, le disco, la soul, le R&B, le
  hip-hop et le reggae. MaZ Mix les reconnaît au nom du dossier, sinon au genre
  écrit dans le fichier ;
- compte les mesures et les phrases des deux morceaux et fait tomber le
  changement de basse sur le « 1 » d'une phrase ;
- si la basse arrive plus tard que la batterie, le lance aussi à l'avance, pour
  que la basse arrive pile au changement ;
- ne laisse pas de trou sans basse : si celle du nouveau morceau arrive plus tard,
  l'ancienne reste jusque-là, et si l'ancienne s'arrête avant le changement, la
  nouvelle prend sa place à la mesure d'avant ;
- repère où ça chante dans chaque morceau. Il laisse le chanteur finir sa phrase
  avant de sortir le morceau, quitte à partir jusqu'à 64 temps plus tôt pour
  tomber entre deux phrases. Si ça chante sans arrêt, la voix s'efface en
  douceur ;
- évite deux voix en même temps. Quand les deux morceaux chantent tout du long
  (rap, dancehall, R&B), il passe d'une phrase à l'autre en une mesure ;
- mélange longtemps les morceaux dont les clés vont ensemble. Si elles se
  heurtent, les deux mélodies se croisent en quelques temps sans rester
  superposées ;
- termine le mix avant que le morceau en cours ne baisse de lui-même ;
- échange les basses à l'EQ ou avec les stems. Avec un fichier stems, fait
  sortir la voix avant que l'autre n'entre ;
- si les tempos sont trop éloignés, lance le morceau suivant d'un coup, là où
  tous les instruments sont là, et coupe le précédent en 4 temps, si possible à
  la fin d'une phrase chantée ;
- sans grille de temps, fait un fondu simple.

En dehors des intros de musique électronique, la durée est arrondie à 8, 16, 32
ou 64 temps, sauf si un break demande plus. Le bouton **Atténue** lance le mix à
la prochaine mesure.

Tant que l'IA n'a pas fini d'écouter un morceau, MaZ Mix connaît son BPM mais pas
la place des temps. Il ne superpose donc pas les deux rythmes : **Atténue** attend
la fin de l'écoute, puis lance le mix calé. Si le morceau se termine avant, le
passage dure 2 secondes au plus. L'automix fait écouter à l'avance les 3 prochains
morceaux de la liste. Quand tu avances un morceau au-delà du début du mix, le mix
est recalculé pour partir sur la mesure suivante.

### L'IA qui compte les temps

MaZ Mix analyse chaque morceau avec **Beat This!**, une IA libre de l'université
de Linz (licence MIT). Elle suit un batteur dont le tempo bouge et trouve le
premier temps de chaque mesure. Pour un morceau fait à la machine, MaZ Mix garde
un seul tempo du début à la fin, même pendant les breaks sans batterie. Les
versions pour DJ qui changent de tempo en route (« Transition 125-100 BPM ») ont
une grille pour chaque partie. Dans une version Extended faite maison, l'intro et la fin ajoutées
gardent leur propre tempo, même s'il n'a qu'un demi-BPM d'écart avec le titre.
Tout se passe sur ton ordinateur. L'analyse prend
de 10 à 30 secondes par morceau, au chargement : pour tout préparer d'avance,
sélectionne tes morceaux dans **Analyser** et lance l'analyse.

Les morceaux déjà analysés par une ancienne version sont analysés à nouveau, sauf
ceux dont le BPM est verrouillé (cadenas). Une grille écrite par MaZ Tri est
gardée. Le choix se fait dans **Préférences > Détection de battement**.

### L'IA qui repère les voix

Pendant la même analyse, MaZ Mix note aussi où il y a de la basse, et une deuxième
petite IA note où ça chante ou rappe. Elle a
appris en écoutant environ 120 morceaux de tous les styles, dont la voix avait été
séparée par Spleeter, un outil libre de Deezer. Elle prend parfois un synthé pour
une voix : dans ce cas, c'est la mélodie que MaZ Mix laisse finir.

### Le Cue sur le premier kick

Après l'analyse, le Cue est posé sur le premier kick qui tombe sur un « 1 », et
le morceau est chargé à cet endroit. Un Cue que tu as placé toi-même n'est jamais
déplacé. Le **Master Tempo** est activé d'office sur toutes les platines, son
bouton est sous le disque.

Avec la DJM-S11, laisse les faders des voies ouverts et le crossfader au centre :
MaZ Mix règle le niveau de chaque platine avant la table. Le contrôle vinyle est
désactivé quand l'automix démarre, réactive-le ensuite pour scratcher.

## État et retours attendus

Le mapping DJM-S11 a été écrit d'après la liste officielle des messages MIDI
Pioneer, sans la table sous la main : il faut le tester. Note pour chaque bouton
ou pad qui ne fait pas ce qui est écrit ici (et le mode de pads utilisé), et
envoie aussi le journal : **Aide > Ouvrir le dossier des réglages > mixxx.log**.
