# Manuel Utilisateur RigMatrix — v2.3.3.12

> Hôte audio nodal temps réel pour la scène et le studio (VST3 / AU sur macOS, VST3 sur Windows).  
> *Version anglaise : [MANUAL_EN.md](MANUAL_EN.md) • Versions HTML : [MANUAL_FR.html](MANUAL_FR.html) / [MANUAL_EN.html](MANUAL_EN.html)*

---

## Sommaire

1. [Démarrage Rapide — Votre Premier Son en 3 Minutes](#chapitre-1--démarrage-rapide--votre-premier-son-en-3-minutes)
2. [Architecture Rig / Preset / Scene, Blocs Globaux (`GLB` vs `S/O`) & Groupes Radio](#chapitre-2--architecture-rig--preset--scene-blocs-globaux-glb-vs-so--groupes-radio)
3. [Hiérarchie du BPM, Signature Rythmique & `Click` Global](#chapitre-3--hiérarchie-du-bpm-signature-rythmique--click-global)
4. [Canevas Nodal, Clonage, `Global Output EQ`, `Pedalboard` & `Live View` (`SCENES` / `LOOPER`)](#chapitre-4--canevas-nodal-clonage-global-output-eq-pedalboard--live-view-scenes--looper)
5. [`LOOPER6` — Le Looper 6 Pistes × 4 Sections (`A/B/C/D`) de Scène & Composition](#chapitre-5--looper6--le-looper-6-pistes--4-sections-abcd-de-scène--composition)
6. [Guide des 20 Autres Modules Internes RigMatrix](#chapitre-6--guide-des-20-autres-modules-internes-rigmatrix)
7. [Réseau `Stage Network & FOH Sync`](#chapitre-7--réseau-stage-network--foh-sync)
8. [Assignations MIDI, Protocole Fractal SysEx (FAMC / MFC-101 / RJM), `MIDI Message Blocks` & Raccourcis](#chapitre-8--assignations-midi-protocole-fractal-sysex-famc--mfc-101--rjm-midi-message-blocks--raccourcis)

---

## Chapitre 1 — Démarrage Rapide : Votre Premier Son en 3 Minutes

![Démarrage Rapide — Premier Rig](assets/quickstart_first_rig.svg)

### 1.1 Configuration audio et scan des plugins
1. Ouvrez **`Preferences → Audio / MIDI Setup...`**.
   - Sélectionnez votre interface audio, la fréquence d'échantillonnage (**44,1 à 96 kHz**) et un buffer de **64 ou 128 samples** pour la scène.
   - Ne cochez que les entrées et sorties physiques réellement utilisées afin de garder un canevas lisible.
2. Vérifiez les options moteur dans **`Preferences`** :
   - **`Multi-CPU Parallel Engine`** : répartit les branches parallèles du graphe sur les cœurs temps réel haute priorité (P-Cores).
   - **`Low-Latency Mode (PDC Off)`** : coché par défaut en live. Désactive la compensation globale de latence afin qu'un plugin à latence (harmoniseur, limiteur lookahead) placé en parallèle n'ajoute **0 sample** de retard à votre signal guitare direct. Décochez-le en studio pour aligner toutes les branches au sample près.
3. Lancez le scan de vos plugins via **`Scan VST3/AU`** (bouton **`Paths...`** pour ajouter des dossiers personnalisés). Le scan tourne dans un processus isolé anti-crash et met automatiquement en liste noire les plugins défectueux. Les formats **VST3** et **AU** sont affichés explicitement.

### 1.2 Câbler votre premier Preset et vos deux premières Scènes
1. Faites un **clic droit** sur le canevas (ou glissez-déposez depuis **`Scan VST3/AU`**) pour ajouter :
   - un préampli / ampli VST3 ou AU,
   - un simulateur d'enceinte / IR Loader.
2. Tirez les câbles :
   - **`Audio Input` (`In 1`)** → entrée de l'ampli,
   - sortie de l'ampli → entrée du Cabinet IR,
   - sorties **`L/R`** du Cabinet IR → **`Audio Output` (`Out 1 / Out 2`)**.
3. Réglez votre son **Clean**, puis cliquez sur **`Save Scene *`** (qui passe en orange dès qu'un réglage, bypass ou câble change) pour enregistrer la **Scène 1**.
4. Passez à la **Scène 2**, changez le canal de l'ampli en **Solo / Lead**, ajoutez un Delay ou un Boost si souhaité, puis cliquez à nouveau sur **`Save Scene *`**.
5. Enregistrez le concert complet avec **`Cmd/Ctrl + S`** (`File → Save Rig`) dans un fichier **`.rigmatrix`**.

> **Astuce :** Double-cliquez directement sur un fichier `.rigmatrix` dans le Finder (macOS) ou l'Explorateur (Windows) pour lancer RigMatrix et charger le concert immédiatement. Tous les plugins configurés sont pré-chargés au démarrage (*Pre-Warming*) afin que chaque changement de preset sur scène soit instantané et sans clic.

### 1.3 Reprise de session & mémorisation de la vue
- **`Canvas → Start on Last Preset / Scene`** *(décochée par défaut)* :
  - Lorsque cette option est cochée, RigMatrix rouvre automatiquement votre fichier `.rigmatrix` sur le **dernier Preset** et la **dernière Scène** actifs.
  - À la fermeture de l'application (ou avant d'ouvrir/créer un autre Rig), RigMatrix effectue une **mise à jour chirurgicale** de la seule balise d'en-tête `<MATRIX_CORE ...>` du `.rigmatrix` pour y inscrire `lastPreset` et `lastScene`, **sans jamais sauvegarder les modifications non enregistrées** des plugins, câbles ou scènes (écriture atomique via fichier temporaire).
  - Si vous avez déjà enregistré via `Save Rig`, aucune écriture supplémentaire n'est effectuée.
- **Mémorisation de la vue active dans le `.rigmatrix` :**
  - Le fichier `.rigmatrix` mémorise également la vue principale affichée (`mainViewMode` : **`GRAPH`**, **`PEDALBOARD`** ou **`LIVE VIEW`**) ainsi que l'onglet actif de la `LIVE VIEW` (`liveViewLooperTab` : **`SCENES`** ou **`LOOPER`**). À la réouverture, RigMatrix revient exactement sur votre environnement de jeu.
  - Les anciens fichiers `.rigmatrix` restent 100 % rétrocompatibles (défaut : `GRAPH` / `SCENES` / Preset `000` Scène `1`).

---

## Chapitre 2 — Architecture Rig / Preset / Scene, Blocs Globaux (`GLB` vs `S/O`) & Groupes Radio

![Hiérarchie Rig / Preset / Scene & Groupes Radio](assets/arch_hierarchy.svg)

### 2.1 Les 3 niveaux d'un concert `.rigmatrix`

| Niveau | Portée | Contenu principal |
| :--- | :--- | :--- |
| **1. Rig (`.rigmatrix`)** | Tout le concert | 128 Presets (`000..127`), bloc `<RIG_GLOBAL>` (modules **`S/O`** et **`GLB`** instanciés une seule fois en RAM et sur disque), **`Rig Global Groups`**, mapping PC (`PCMAP`), réglages réseau et état de vue (`mainViewMode`, `liveViewLooperTab`, `lastPreset`, `lastScene`). |
| **2. Preset (`000..127`)** | Un morceau / configuration | Pool de modules locaux VST3/AU et internes, **`Preset Groups`**, `MIDI Modifiers`, cartes **`Pedalboard`** et 128 Scènes. |
| **3. Scene (`1..128`)** | Une partie (Intro, Couplet, Solo…) | **Topologie nodale propre à chaque scène** (câblage indépendant), état `Active / Bypass` des blocs locaux et globaux, gains In/Out, BPM initial de scène (`40..300`, `0` = non assigné) et snapshot binaire des modules locaux. |

- **Setlist Manager (`File → Organize Presets (Copy / Swap / Move)...`) :** réordonnez vos presets par glisser-déposer, utilisez `Copy/Paste` (duplication avec nouveaux UIDs uniques), `Swap` (échange de deux presets) ou `Clear` (remise à zéro avec confirmation).
- **`Scene Revert` (`Preferences → Audio / MIDI Setup...`) :**
  - **`Scene Revert: ON (Reload saved scene)`** *(mode concert)* : recharge toujours l'état sauvegardé de la scène lorsque vous y revenez.
  - **`Scene Revert: OFF (Keep live edits)`** *(mode répétition / balance)* : conserve vos retouches en direct pendant que vous naviguez entre les scènes.
  - Le CC système **`Revert All`** (`CC 18` par défaut) purge les modifications temporaires **et** restaure l'état binaire sauvegardé des blocs globaux (`S/O` / `GLB`), puis recharge la scène en affichant `"Scenes Reverted!"`.
- **Undo / Redo (`Cmd/Ctrl + Z` / `Cmd/Ctrl + Shift + Z`) :** 30 niveaux d'annulation sur le graphe (purgés au changement de preset).

### 2.2 Blocs Globaux : `S/O` (Spillover) vs `GLB` (Global Only)

Promouvoir un module en bloc global lui attribue un identifiant `globalSpilloverId` (`1..99`) : il est stocké **une seule fois** dans `<RIG_GLOBAL>` (sans gonfler le fichier `.rigmatrix`) et partagé sur l'ensemble des 128 presets.

- **`S/O` — Spillover (badge turquoise) :**
  - Idéal pour les **Delays, Reverbs et effets à queue sonore**.
  - Au bypass, le module reste alimenté par du silence pendant que le signal dry traverse sans coupure (`spillBuf`) : la queue sonore s'éteint naturellement.
  - Dès que le niveau de sortie reste inférieur à **`-90 dBFS`** (`< 0.0000316`) pendant ~500 ms (`24 000` samples @ 48 kHz), le moteur met le module en **veille CPU automatique** (sauf **`LOOPER6`**, qui continue toujours de tourner pour garder sa synchronisation d'horloge).
- **`GLB` — Global Only (badge bleu) :**
  - Idéal pour un **compresseur master, `Click`, `BackingTrack` ou EQ global**.
  - Partagé sur les 128 presets, mais coupe net au bypass (pas de spillover ni de veille `-90 dBFS`).

### 2.3 Groupes Radio (`Rig Global Groups` vs `Preset Groups`)

Les groupes implémentent une **exclusion mutuelle (radio)** : activer un membre passe automatiquement tous les autres membres du groupe en bypass (y compris les partenaires liés par CC / FAMC).

Dans la fenêtre **`Groups`** (en-tête sélecteur `Scope`), deux portées sont disponibles :
1. **`Scope: Rig Global Groups (S/O Modules)`** — s'applique à **tout le concert** et ne liste que les modules globaux (`[S/O #<id>]`).
2. **`Scope: Preset Groups (Active Preset)`** — s'applique au **preset actif** et permet de regrouper librement des modules **locaux** ET des modules **globaux `[S/O]`**.

Vous pouvez renommer chaque groupe directement pour documenter votre Rig (ex. *"Main Delays"*, *"Drives Lead"*).

#### Exemple concret à 3 modules (superposition `Rig Group` + `Preset Group`)
- Vous avez **2 délais globaux `S/O`** (*Delay 1 — Digital* `[S/O #1]` et *Delay 2 — Tape* `[S/O #2]`) placés dans un **`Rig Global Group`** *"Main Delays"* : ils sont exclusifs sur les **128 presets**.
- Dans le preset **`004 Lead`**, vous ajoutez un **3e délai local** (*Delay 3 — Shimmer*), puis vous créez un **`Preset Group`** contenant *Delay 2* (`[S/O #2]`) et *Delay 3* (`[LOCAL]`).
- Résultat : dans `004 Lead`, activer *Delay 3* coupe automatiquement *Delay 2* (via le `Preset Group`), tandis que *Delay 1* et *Delay 2* restent toujours mutuellement exclusifs partout dans le concert (via le `Rig Global Group`).

---

## Chapitre 3 — Hiérarchie du BPM, Signature Rythmique & `Click` Global

![Hiérarchie BPM & Signature Rythmique](assets/bpm_hierarchy.svg)

### 3.1 Ordre de priorité exact du `MasterTempoEngine`

`MasterTempoEngine` est l'horloge maître unique et lock-free (BPM borné à **`40.0 – 300.0`**, position continue `ppqPosition`, signature `timeSigNum` / `2^timeSigDen`) :

1. **Stage Network Master (LAN)** — si la machine est **Slave** et synchronisée (`isSyncedToMaster`), le BPM réseau écrase le tempo local et verrouille le `Click` (`externalClockLocked = true`).
2. **`BackingTrack` en lecture avec Tempo Map (`.mid` / `Auto .MID`)** — passe `isDrivenByTrack = true` et pilote directement `ppqPosition`, `bpm` et la signature rythmique à partir des événements méta MIDI.
3. **`BackingTrack` en lecture en mode Manuel** — passe `isDrivenByTrack = true` et pilote `ppqPosition`, `bpm` et la signature manuelle du morceau.
4. **Mode Autonome (`!isDrivenByTrack`) :**
   - **BPM initial de Scène** (`40..300`, `0` = non assigné) : appliqué au rappel de scène et recale `ppqPosition` sur le temps suivant (`floor(ppq) + 1.0`).
   - **`Tap Tempo`** (`2 à 5 taps` configurables, timeout `1500 ms`, intervalle mini `180 ms`, filtrage médian des valeurs aberrantes à **±12 %**) : prend la priorité pendant `1500 ms` sur l'horloge MIDI entrante.
   - **`MIDI Clock` entrant (24 PPQN)** : lissé (`0.85 * ancien + 0.15 * instantané`) entre `40` et `300 BPM`.

### 3.2 Consommateurs synchronisés
- **`Click` Global** (publie sa signature rythmique dans `MasterTempoEngine` lorsque `!isDrivenByTrack`),
- **`LOOPER6`** (grille de mesures calée sur `ppqPosition` + time-stretch automatique WSOLA Keep-Pitch),
- **`AudioPlayHead`** (transmis aux plugins VST3/AU hôtes : delays, tremolos, arpégiateurs, modulations),
- **`MIDI Clock Out` (24 PPQN)** (pour pédales externes et boîtes à rythmes),
- **Machines `Slaves` réseau** (BPM, numéro de battement et MIDI transmis même en cas de *SR Mismatch*).

### 3.3 Module `Click` Global (mono)
- **Redémarrage propre :** repart toujours sur le temps 1 lors du passage `BYP → ON`, et continue sans coupure entre les scènes.
- **Paramètres :**
  - `Beats/Bar` (`1..32`, défaut `4`) et `Beat Unit` (`1` ronde, `2` blanche, `4` noire *(défaut)*, `8` croche, `16` double-croche),
  - `Timbre` : `Soft Sine`, `Woodblock` *(défaut)*, `Cowbell`,
  - `Normal Freq` / `Accent Freq` (`250 – 3500 Hz`, défauts `800 Hz` / `1600 Hz`),
  - `Normal Vol` (`-6.0 dB`), `Accent Vol` (`0.0 dB`), `Master Vol` (`-6.0 dB`, plage `-60..+6 dB`, `<= -59.9` = mute).
- **Mode esclave réseau :** les sélecteurs de signature se verrouillent et le clic suit directement les tops réseau du Master sans dérive.

---

## Chapitre 4 — Canevas Nodal, Clonage, `Global Output EQ`, `Pedalboard` & `Live View` (`SCENES` / `LOOPER`)

### 4.1 Ergonomie du canevas (`GRAPH`)
- **Anatomie d'un bloc :** ports **turquoise** (gauche) = Entrées audio ; ports **orange** (droite) = Sorties audio ; port **jaune** (bas du `Noise Gate`) = Entrée *Sidechain Key* ; croix rouge = suppression (le plugin est retiré dans le pool mémoire anti-crash).
- **Câblage & Repatching :** tirez d'une sortie vers une entrée. Saisissez l'un des **anneaux d'extrémité** d'un câble existant pour le rebrancher ailleurs sans le supprimer, ou cliquez sur la **croix rouge centrale** pour le déconnecter.
- **Lasso & Zoom :** glissez dans le vide pour sélectionner et déplacer plusieurs blocs ensemble. **`Cmd/Ctrl + Molette`** pour zoomer (**40 % à 160 %**).
- **Menu `Canvas` :**
  - `Presets / Scenes Sidebar`, `Telemetry & Network Sidebar`,
  - `Hide Unwired Audio Modules`, `Hide MIDI Modules`,
  - `Auto-Fit I/O Block Width`,
  - `Start on Last Preset / Scene`,
  - `Live View` (`Cmd/Ctrl + L`), `Fullscreen` (`Cmd/Ctrl + F`).

### 4.2 Clonage inter-fenêtres & `Global Output EQ`
- **Clonage par glisser-déposer :** glissez l'icône des **deux carrés superposés** (barre supérieure d'une fenêtre de module) vers une autre fenêtre du même type pour cloner tous ses réglages DSP, sa couleur et ses assignations MIDI.
- **`Global Output EQ` :** cliquez sur le bouton **`EQ`** du bloc **`Audio Output`** pour ouvrir l'égaliseur paramétrique 9 bandes master indépendant des presets, avec gestion de profils matériels sauvegardés (ex. *FRFR*, *Wedge*, *Studio*, persistés dans `RigMatrix_Hardware.xml`).

### 4.3 Vue `PEDALBOARD`
- Vue principale `1` : affiche vos plugins et modules épinglés (par preset) sous forme de cartes HD avec bouton de bypass et ouverture directe de l'éditeur.
- Bouton **`+ Pedals...`** pour épingler/retirer des modules (hors `Audio Input/Output`).
- Tailles de cartes **`S` / `M` / `L` / `XL`** (`160`, `220`, `290`, `370 px`, sauvegardées dans les préférences matérielles).

### 4.4 Vue `LIVE VIEW` (`Cmd/Ctrl + L`) — Onglets `SCENES` & `LOOPER`
- Bandeau supérieur : navigation Preset `<` / `>`, nom du Preset et de la Scène actifs, charge **`CPU: X.X %`**, accordeur galvanométrique compact, et sélecteur d'onglets **`SCENES`** / **`LOOPER`**.
- **Onglet `SCENES` *(défaut)* :** grille tactile 4 colonnes des scènes (8 scènes en mode `FAMC`, jusqu'à 128 en `Standard MIDI`).
- **Onglet `LOOPER` :** affiche **directement en plein écran l'interface complète du `LOOPER6`** (une instance `Editor` dédiée, sans aucun conflit avec l'éventuelle fenêtre flottante du graphe). Si aucun `LOOPER6` n'est présent dans le Rig, un message guide l'utilisateur (*"No LOOPER6 module in current Rig — add one in Patch Editor"*). L'onglet sélectionné est mémorisé dans le `.rigmatrix`.
- **Accordeur plein écran (`TUNER` / `Échap`) :** engager l'accordeur coupe automatiquement la sortie audio (`tunerMuteActive`) et agrandit le galvanomètre en plein écran dans la `LIVE VIEW` (hors `LIVE VIEW`, une fenêtre flottante s'ouvre). Appuyer sur **`Échap`** ferme l'accordeur et **restaure immédiatement** l'onglet actif (`SCENES` ou `LOOPER`).

---

## Chapitre 5 — `LOOPER6` : Le Looper 6 Pistes × 4 Sections (`A/B/C/D`) de Scène & Composition

![LOOPER6 — 6 Tranches × 4 Sections, Grille Maître & Auto-Rec](assets/looper6_studio.svg)

`LOOPER6` est un looper multipiste temps réel **lock-free** conçu pour la scène : **6 pistes stéréo indépendantes × 4 sections (`A`, `B`, `C`, `D`) = 24 boucles stéréo** (jusqu'à 32 mesures / 64 s par slot si ≥ 16 Go RAM, sinon 32 s).

### 5.1 Les 6 tranches indépendantes & code couleur
Chaque tranche possède une couleur dédiée (barre d'accent, contour, titre, LED, mini-curseur et forme d'onde principale) :

| Tranche | Couleur | Hex | CCs par défaut (`SEL / REC / DEL / PLAY`) | Paire `Audio out` (Multi-Out) |
| :--- | :--- | :--- | :--- | :--- |
| **`TRK 1`** | Turquoise | `#2ec4b6` | `CC 104 / 105 / 106 / 107` | `1-2` |
| **`TRK 2`** | Bleu ciel | `#4ea8de` | `CC 108 / 109 / 110 / 111` | `3-4` |
| **`TRK 3`** | Orange | `#ff9f1c` | `CC 112 / 113 / 114 / 115` | `5-6` |
| **`TRK 4`** | Jaune doré | `#e9c46a` | `CC 116 / 117 / 118 / 119` | `7-8` |
| **`TRK 5`** | Violet | `#9b5de5` | `CC 120 / 121 / 122 / 123` | `9-10` |
| **`TRK 6`** | Rose corail | `#f15bb5` | `CC 124 / 125 / 126 / 127` | `11-12` |

- **Mini-curseur par tranche :** affiché juste sous le titre. Il **continue d'avancer en silence même en `STOP`** (avance fantôme) afin que la piste la plus longue serve en permanence de guide rythmique et de référence de phase.
- **Boutons par tranche :**
  - **`SEL`** : sélectionne la tranche (focus forme d'onde + cible des paramètres MIDI `Selected Track Volume` et `Selected Track Pan`). Enclencher `REC` sélectionne automatiquement la piste.
  - **`REC`** *(états dynamiques : `REC`, `REC...`, `ARM`, `WAIT...`, `OVD?`, `OVD`)* : arme / enregistre / overdub calé sur la mesure avec micro-fondu 5 ms.
  - **`DEL`** *(états dynamiques : `DEL`, `DEL?`, `CNCL`, `UNDO`)* : annule un enregistrement en cours (`CNCL`), restaure la prise précédente (`UNDO`), ou arme la suppression en **fin de boucle** avec fade-out 5 ms (`DEL?`) — **double-appui < 300 ms** pour suppression immédiate.
  - **`PLAY / STOP`** *(états dynamiques : `PLAY`, `PLAY?`, `STOP`, `STOP?`)* :
    - *Appui simple* : arme l'arrêt (fade-out 5 ms sur le temps 1 de la boucle suivante).
    - *Double-appui rapide (`< 300 ms`)* : arrêt d'urgence immédiat (fade-out 5 ms).
    - *Reprise (`PLAY`)* : verrouillée en phase sur la piste la plus longue (ou sur la mesure courante du Click si aucune autre boucle n'existe).
- **`Start Sync` :** **`Instant`** *(défaut, reprise immédiate calée en phase)* ou **`Next Bar`** *(attend la mesure suivante)*.
- **`Mono In`** *(activé par défaut)* : duplique l'entrée 1 vers `L` et `R` pour une guitare mono.
- **`Multi-Out (12ch)` & `Audio out` :** en mode Stereo Mix *(défaut)*, tout sort sur `Out 1-2`. En mode `Multi-Out (12ch)`, les 12 sorties sont numérotées dans le graphe (`1L/1R` à `6L/6R`) et chaque tranche choisit sa paire stéréo **`Audio out`** (`1-2`, `3-4`, `5-6`, `7-8`, `9-10`, `11-12` — plusieurs tranches peuvent partager la même paire).
- **`Selected Track Volume` (`selTrkVol`) & `Selected Track Pan` (`selTrkPan`) :** un seul paramètre MIDI exposé chacun, pilotant uniquement la tranche `SEL` avec **rattrapage doux (*soft-takeover*)** et témoin **point orange** tant que la pédale n'a pas croisé la valeur mémorisée (seuil `±0.04`).
- **Continuité en `BYP` :** lorsque le bloc `LOOPER6` est bypassé, un fade-out de **5 ms** coupe uniquement sa sortie audio — l'horloge, les curseurs, les sections `A/B/C/D` et la pré-capture continuent de tourner (jamais de veille CPU même en `S/O`).

### 5.2 Les 4 Sections Globales (`A`, `B`, `C`, `D`) & l'Overdub par slot
- Basculez entre **`A`**, **`B`**, **`C`**, **`D`** (`CC 100..103` par défaut) : le bouton clignote pendant l'attente, puis les 6 pistes **et** le `BackingTrack` (en mode `Loop`) basculent **au sample exact de la fin de boucle** via `SectionSyncBus`.
- **Pré-armement `REC` inter-sections (`A → B`) :** appuyer sur `REC` pendant qu'une transition de section est en attente arme la piste pour démarrer l'enregistrement dès le sample 0 de la nouvelle section (`B`), sans polluer la section sortante (`A`). Appuyer sur `DEL` (`CNCL`) annule ce pré-armement.
- **Overdub illimité (`OVD`) + `UNDO` par slot :** chaque combinaison `(Tranche 1..6, Section A..D)` possède son propre buffer Undo (copie avant overdub ou avant quantification `Auto Pocket`). *Note : l'overdub est bloqué pendant qu'une boucle est étirée par WSOLA (`|BPM − recBPM| ≥ 0.05`) afin d'éviter toute corruption de grille.*

### 5.3 La fenêtre principale : Afficheur superposé & Grille Maître
- La boucle la plus longue de la section active est automatiquement identifiée comme **référence de grille (`[Ref: TRK X]`)**.
- Elle apparaît **en filigrane translucide** sur 100 % de la largeur (même si la tranche sélectionnée est vide !) avec les lignes et numéros de mesures (`1`, `2`, `3`…).
- La tranche sélectionnée s'affiche par-dessus **à son échelle temporelle réelle** (ex. une boucle de 2 mesures occupe 50 % d'une boucle maître de 4 mesures) avec un **double curseur synchronisé** (curseur couleur de la piste sélectionnée + curseur référence de la boucle maître).

### 5.4 Quantification, `Auto Pocket` & Time-Stretch WSOLA Keep-Pitch
- **Quantification :** `Off` (libre à 100 %), `Bar Only` *(défaut : cale début/fin de boucle sur la mesure)*, `1/8` (croche), `1/16` (double-croche).
- **Curseur `Strength` (`0..100 %`, défaut `75 %`)** et mode **`Auto Pocket`** *(activé par défaut)* :
  - En arrière-plan (zéro impact audio), un détecteur d'attaques **HPF > 1,8 kHz** mesure le **décalage médian** du guitariste.
  - Une **zone morte de ±18 ms** autour de ce pocket préserve le jeu *"au fond du temps"* (*laid-back*) ; seules les attaques réellement hors-grille sont recalées aux passages à zéro par crossfade 5 ms. La prise brute est conservée pour **`UNDO`**.
- **WSOLA Keep-Pitch automatique :** dès que le BPM du Rig change (`|BPM − recordedBpm| ≥ 0.05`, plage `0.5×` à `2.0×`), chaque boucle suit le Click **sans altérer la hauteur de la guitare** : fenêtre **Hann complémentaire exacte** (`wB = 1.0 − wA`), grain **`64 ms`**, hop **`32 ms`**, recherche de corrélation de phase **`±13 ms`** (fenêtre `16 ms`, pas `4`). À BPM identique, la lecture est directe bit-à-bit (0 surcoût CPU).

### 5.5 Déclenchement audio `Auto-Rec` (`Beat 1` vs `+ Pickup` Anacrouse)
- **Décochée par défaut** (`Auto-Rec`) pour préserver le comportement standard tant qu'on ne l'active pas.
- **Triple protection anti-frottement :** filtre passe-bande 1er ordre **`120 Hz – 2,5 kHz`** + enveloppe 5 ms + **maintien `45 ms`** au-dessus du seuil (`-55.0` à `-10.0 dB`, défaut **`-32.0 dB`**, hystérésis `0.7×`) → ignore les clics de médiator et bruits de main gauche sur son saturé. LED **verte** de validation de signal + libellé **`WAIT...`** sur le bouton `REC` armé.
- **Buffer circulaire continu de `4,0 s` :**
  - **`Beat 1`** : si l'attaque survient dans la 1re moitié de la mesure, recule exactement jusqu'au temps 1 (zéro mesure vide). Si elle survient dans la 2e moitié, attend le temps 1 suivant.
  - **`+ Pickup` (Anacrouse)** : si l'attaque survient dans la 2e moitié de la mesure (levée), démarre la boucle principale pile sur le temps 1 suivant et **place automatiquement la levée à la fin de la boucle** (jusqu'à une demi-mesure) pour des enchaînements naturels.

### 5.6 Canal MIDI dédié & Détection de conflit
- **Canal MIDI par défaut : `MIDI Ch 16`** (`1..16`, sans `Omni` — le **Canal Système** réservé de RigMatrix est automatiquement exclu de la liste pour éviter tout conflit).
- **Alerte au chargement d'un `.rigmatrix` :** si le canal configuré sur un `LOOPER6` entre en conflit avec des modifiers, CCs de bypass ou `PCMAP`, RigMatrix affiche une boîte de dialogue native recommandant de changer de canal.
- **Table complète des 28 CCs par défaut (tous reconfigurables via `MIDI Map`, déclenchement `CC >= 64`) :**
  - `CC 100` → Section **`A`**, `CC 101` → Section **`B`**, `CC 102` → Section **`C`**, `CC 103` → Section **`D`**
  - `CC 104..107` → `TRK 1` (`SEL / REC / DEL / PLAY`)
  - `CC 108..111` → `TRK 2` (`SEL / REC / DEL / PLAY`)
  - `CC 112..115` → `TRK 3` (`SEL / REC / DEL / PLAY`)
  - `CC 116..119` → `TRK 4` (`SEL / REC / DEL / PLAY`)
  - `CC 120..123` → `TRK 5` (`SEL / REC / DEL / PLAY`)
  - `CC 124..127` → `TRK 6` (`SEL / REC / DEL / PLAY`)

---

## Chapitre 6 — Guide des 20 Autres Modules Internes RigMatrix

RigMatrix intègre **21 modules internes** (`Doud / RigMatrix` dans `Scan VST3/AU` : `LOOPER6` détaillé au chapitre 5 + les 20 variantes ci-dessous) :

| Module (Mono / Stéréo) | Rôle & Paramètres exacts | Réglage type |
| :--- | :--- | :--- |
| **`Backing Track (Stereo)`** | Lecteur playlist (`WAV, AIFF, FLAC, OGG, MP3, M4A`). `Output Gain` (`-60..+12 dB`), `Stop at Track End` *(défaut ON)*, mode **`Loop`** (pré-chargement RAM `≤ 5 min`, micro-crossfade **`4 ms`**), tags uniques **`A/B/C/D`**, option **`Auto A-D`** (mappe les 4 premières pistes), **`1-Bar Count-In`**, Tempo Map **`.mid`** (liaison auto si même nom) et générateur **`Auto .MID`** (`480 TPQ`, flux double-bande kick 150 Hz + snare, `68..168 BPM`, détection `3/4` vs `4/4` vs `6/8`). Synchro bidirectionnelle `SectionSyncBus` avec `LOOPER6`. | Activer `Loop` + `Auto A-D` pour piloter couplet/refrain en direct avec `LOOPER6`. |
| **`Click (Metronome Mono)`** | Métronome global `Beats/Bar` (`1..32`), `Beat Unit` (`/1.. /16`), `Timbre` (`Soft Sine`, `Woodblock`, `Cowbell`), fréquences (`250..3500 Hz`), volumes Normal/Accent/Master (`-60..+6 dB`). | `Woodblock`, `Accent 1600 Hz (0 dB)`, `Normal 800 Hz (-6 dB)`. |
| **`Mono / Stereo Parallel Mixer`** | Mélange `In 1/2` (Main) et `In 3/4` (Parallel). **`Mix`** (`0..100 %`, défaut `50 %`), **`Output Level`** (`-12..+12 dB`). | Reverb/Delay 100 % Wet sur `In 3/4`, `Mix 25 %`. |
| **`Mono / Stereo Feedback Loop`** | Boucle `Snd/Ret` douce avec saturation `tanh`. **`Feedback`** (`0..100 %`, défaut `35 %`). | Delay auto-oscillant contrôlé. |
| **`Mono / Stereo UltraFeedback Loop`** | Boucle `Snd/Ret` étendue. **`Feedback`** (`0..150 %`, défaut `75 %`), **`Ceiling`** (`-12..+12 dB`, défaut `+6 dB`). | `Feedback 110–130 %` + `Ceiling +3 dB` pour des nappes *Freeze*. |
| **`Mono / Stereo Noise Gate (Sidechain)`** | **`Threshold`** (`-90..0 dB`, `-45`), **`Hysteresis`** (`-20..0 dB`, `-6`), **`Reduction`** (`-100..0 dB`), **`Attack`** (`0.1..50 ms`, `0.5`), **`Hold`** (`0..500 ms`, `40`), **`Release`** (`5..1000 ms`, `120`), **`SC LowCut`** (`20..500 Hz`, `85`), **`SC HighCut`** (`500..20000 Hz`, `4500`), **`Lookahead`** (`1.5 ms`, ON par défaut), entrée jaune **`Key`**. | Guitare claire directe sur `Key` pour ouvrir un Gate placé après un ampli high-gain. |
| **`Mono / Stereo 9-Band Parametric EQ`** | 9 bandes (`1:LC` à `9:HC`, fréquences défaut `80..12000 Hz`), gain **`-15..+15 dB`**, Q **`0.3..18.0`**, pentes **`6..24 dB/oct`**, `Output Gain` (`-60..+15 dB`), FFT temps réel (double-clic active/coupe, molette ajuste Q). | Coupe-bas `80 Hz` + léger creux `3200 Hz` pour adoucir une IR. |
| **`Mono / Stereo A/B Box (Router)`** | Routeur sans clic (rampe **`2 ms`**) `1→2` (`Out A/B`) ou `2→1` en mode **`Rev`** (`In A/B` pour commuter deux guitares). | Switch Guitare A / Guitare B en `Rev`. |
| **`PanBox (Mono -> Stereo)`** | Panoramique Mono → Stéréo à puissance constante **`-3 dB`** au centre (lissage `4 ms`), `Pan` (`-1.0..+1.0`). | Placer deux pistes rythmiques à `-0.7` / `+0.7`. |
| **`Mono / Stereo Matrix Mixer`** | Matrice de routage **`1..32` tranches** (jusqu'à 64 ch), mode **`Reverse`**, noms et couleurs dynamiques des blocs connectés, `Gain` (`-60..+12 dB`), `Pan` (`-1..+1`), `Bypass` par tranche, routages `mx_rt_{i}_{o}`. | Mixage in-ear / stems ou dispatching d'effets parallèles multiples. |
| **`Mono / Stereo FX Loop (Hardware)`** | Insert matériel vers une boucle externe (ouverture auto des ports carte son), `Send Gain` / `Return Gain` (`-60..+12 dB`). | Intégrer une pédale analogique favorite dans le graphe. |
| **`MIDI Message Block`** | Listes `ON Messages` / `OFF Messages` (9 types MIDI dont SysEx) + asservissement **`Link to Block (FAMC)`** (voir Chapitre 8). | Déclencher une pédale MIDI externe ou changer le canal d'un ampli au passage de scène. |

---

## Chapitre 7 — Réseau `Stage Network & FOH Sync`

![Câblage Audio Stage Network & FOH Sync](assets/network_audio_routing.svg)

Accessible via **`Preferences → Stage Network & FOH Sync (Multi-Band / Click / Audio IP)...`** (UDP port **`47788`**, signature `'RGMX'`).

### 7.1 Isolation cryptographique, élection Master & Mode Régie `FOH`
- **`Band Name` + `Passphrase` :** isolation cryptographique **SipHash-2-4** (dérivation `bandHash` + `bandSecret` + clés de session 128 bits par `epoch`/`token`). Chaque paquet est authentifié par un tag SipHash-2-4.
- **Priorité Master (`1..999`, `1` = la plus haute) :** élection et résolution automatique des conflits d'époque/priorité.
- **Mode Régie `FOH` multi-groupes :** s'active automatiquement si plusieurs groupes sont cochés (ou forcé). La machine reste **Slave stricte**, affiche un sélecteur de contexte groupe dans la barre latérale droite, **bloque le MIDI entrant par défaut** (`allowMidiInFoh` débrayable) et désactive les retours audio Slave→Master.

### 7.2 Unicast vs Multicast & Profils de latence
| Paramètre | **Unicast** *(défaut)* | **Multicast** *(Live Stage LAN uniquement)* |
| :--- | :--- | :--- |
| **Switch requis** | Tout switch Gigabit standard (100 % Plug & Play) | Switch manageable avec **IGMP Snooping + Querier** (`239.255.x.y`, bloqué sur Wi-Fi / TV / Home) |
| **Slaves audio max** | **8 Slaves audio** (16 Slaves horloge) | **Illimité** |
| **Canaux descendants** | `2 / 4 / 6 / 8` ch | `2 / 4 / 6 / 8 / 16 / 24 / 32` ch |
| **Résolution audio** | `16-bit PCM` (défaut), `24-bit PCM`, `32-bit Float` | `16-bit PCM`, `24-bit PCM`, `32-bit Float` (paquets de `64` samples) |

- **Profils de latence :**
  - **`Live Stage (Low Latency ~4 ms - Playing)`** : buffer gigue ~`5,5 ms` (`128..2048` samples), buffer matériel Slave inchangé, **Multicast autorisé**.
  - **`TV / Video Sync (~45 ms, Buf 512 - No Multicast)`** : buffer gigue ~`50 ms`, force `Buf 512` côté Slave.
  - **`Home Audio / CPL (~350 ms, Buf 1024 - No Multicast)`** : réglable **`350..1000 ms`** (défaut `500 ms`), force `Buf 1024` côté Slave.
- **Compatibilité intelligente `SR Mismatch` :** si un Slave tourne à une fréquence incompatible (ex. `44,1 kHz` bloqué face à un Master `88,2 kHz`), il apparaît en blanc avec pastille rouge **`[SR Mismatch X.Xk - Clock/MIDI Only]`**. Son audio est coupé (libérant un slot audio), mais **l'horloge BPM et tout le MIDI restent transmis**.

### 7.3 Câblage audio réseau descendant (`Net In/Out`) & montant (`Return In/Out`)
- **Flux descendant (`Master → Slaves`) :** câblez vos bus vers **`Net Out 1..N`** sur le Master ; récupérez-les sur **`Net In 1..N`** sur chaque Slave (ex. stems Backing Track, Click, voix témoin). Les ports inutilisés sont étiquetés `(Slave Only)` / `(Master Only)` / `(Inactive)`.
- **Flux montant / retour Slave (`Slave → Master`, max 8 Slaves × 8 ch) :** depuis la barre latérale droite du Master, réglez `Ret: OFF / 2 / 4 / 6 / 8 ch` par Slave.
  - Chaque Slave reçoit une **tranche fixe de 8 ports** : **`Return Out 1..8`** côté Slave → **`[NomSlave] In 1..8`** côté Master.
  - La tranche reste verrouillée même en cas de déconnexion `(Offline)` ou `Ret: OFF` `(Not used)` pour ne jamais décaler les câbles en concert.
  - Utilisez **`Reset Band Slots`** (Master) pour purger les tranches inactives réservées, ou **`Reset Return Slots`** (Slave) pour libérer la réservation locale `Return Out 1..8`.

---

## Chapitre 8 — Assignations MIDI, Protocole Fractal SysEx (FAMC / MFC-101 / RJM), `MIDI Message Blocks` & Raccourcis

![Architecture Bidirectionnelle Fractal / FAMC & Câble MIDI Y](assets/fractal_famc_wiring.svg)

### 8.1 Double règle d'assignation MIDI (Canal Système vs Canaux Libres)

RigMatrix distingue clairement deux niveaux d'assignation :

| Niveau | Mode `Standard MIDI` (`128 CC / 128 Sc`) | Mode `Axe-Fx II Sync` (`FAMC / MFC-101 / RJM`) |
| :--- | :--- | :--- |
| **A. Bypass d'un Bloc (`BYP` / `X-Y`)** | `CC` sur le **Canal Système Réservé** (`systemChannel`, défaut **`Ch 1`**) | Identifiant **`BLK`** ou **`BLK-X/Y`** (`File → Axe-Fx II (FAMC / MFC-101 / RJM) Block -> CC Table...` — *note : 63 définitions de blocs Axe-Fx II implémentées dans la table actuelle, dont 22 avec CC X/Y par défaut ; 8 Scènes*) |
| **B. Paramètres internes (`Cmd/Ctrl + M`)** | `CC` sur un **Canal MIDI Libre (non réservé)** (pédale d'expression, stomp, menus discrets, `Auto-Engage` avec `Off Delay` sur `[BYPASS / AUTO-ENGAGE]`) | Liaison directe vers un **`BLK` Axe-Fx II** (`Axe-Fx II Block Sync`) |

- **CCs Système réservés par défaut (Canal Système `Ch 1`) :**
  - `Tuner` : **`CC 15`** | `Save Scene` : **`CC 16`** | `Save Preset + Rig` : **`CC 17`** | `Revert All` : **`CC 18`** | `Scene Select` : **`CC 34`** | `Tap Tempo` : **`CC 36`**.

### 8.2 Détection dynamique de présence par câblage (`BLK` Bypass & `BLK` Paramètres)
Avant d'envoyer la carte des blocs au pédalier via SysEx (`0x0E`), RigMatrix analyse les connexions réelles du graphe (`wiredNodeUIDs`) :
- Si un module est **débranché (non câblé)** sur le canevas dans une scène ou un preset, **tous les `BLK` qui lui sont associés** (son `BLK` de Bypass **et** les `BLK` liés à ses paramètres internes via `MIDI Modifiers`) sont **automatiquement déclarés absents** au pédalier FAMC / MFC-101.

### 8.3 Ports MIDI réservés Fractal & câblage d'un câble MIDI en Y
- Menu **`Preferences → Axe-Fx II Dedicated MIDI Ports (FAMC / MFC-101 / RJM)...`** *(actif en mode `Axe-Fx II Sync`)*.
- Les ports sélectionnés sont **isolés du `Soft-Thru`**, exclus des entrées `LOOPER6`, et affichés grisés avec **`[FAMC]`** dans `Audio / MIDI Setup`.
- **Câble MIDI en Y :** côté interface USB-MIDI ordinateur, 2 fiches **DIN 5 broches** séparées (`MIDI OUT` TX sur broches 4/5 + `MIDI IN` RX sur broches 1/3) se rejoignent en une fiche DIN **bidirectionnelle unique (5 ou 7 broches)** côté pédalier FAMC Liquid Foot+ / MFC-101 / RJM.

### 8.4 Mapping PC personnalisé (`PCMAP`) & suffixe automatique du nom de scène
- Dans **`File → Rig MIDI PC Mapping...`**, lorsque `Custom PC -> Preset + Scene Mapping` (`useCustomPcMap`) est actif, le nom renvoyé au pédalier via SysEx **`0x0F`** est automatiquement composé de **`"NomDuPreset NomDeLaScene"`** (32 caractères ASCII, rafraîchi via notification `0x21 0x27` à chaque changement de scène).

### 8.5 Accordeur déporté (`0x0D`) & Synchronisation bidirectionnelle
- En mode `Axe-Fx II Sync`, RigMatrix répond aux requêtes firmware (`0x08`), identité (`0x13`), table des blocs (`0x0E`), nom de preset (`0x0F`), numéro de preset (`0x14`), scènes `0..7` (`0x29`), heartbeat (`0x10`) et transmet les données d'accordeur en temps réel (**`0x0D`** : note + déviation fine).

### 8.6 `MIDI Message Blocks` & Asservissement (`Link to Block (FAMC)`)
- Deux listes éditables avec boutons de test : **`ON Messages`** (envoyés à l'activation) et **`OFF Messages`** (envoyés au bypass).
- **9 types de messages supportés :** `Program Change (PC)`, `Control Change (CC)`, `Note On`, `Note Off`, `Pitch Bend (0..16383)`, `Channel Pressure (Aftertouch)`, `Poly Key Pressure`, `Transport (0=Start, 1=Stop, 2=Cont)` et `SysEx (Hex Bytes)`.
- **`Link to Block (FAMC)`** *(mode `Axe-Fx II Sync`)* : asservit le bloc MIDI à un module cible (local ou `[Global]`). Un badge orange **`→ Nom du Bloc`** s'affiche sur le canevas ; le `MIDI Message Block` n'est exposé au pédalier **que lorsque le module cible est câblé** dans la scène active.

### 8.7 Tableau complet des raccourcis clavier

*(Actifs partout dans RigMatrix, y compris lorsque le focus est sur la fenêtre d'un plugin VST3/AU tiers)*

| Raccourci | Action |
| :--- | :--- |
| **`Cmd/Ctrl + N`** | `New Rig` (nouveau concert) |
| **`Cmd/Ctrl + O`** | `Open Rig...` (ouvrir un `.rigmatrix`) |
| **`Cmd/Ctrl + S`** | `Save Rig` (sauvegarder) |
| **`Cmd/Ctrl + Shift + S`** | `Save Rig As...` (enregistrer sous) |
| **`Cmd/Ctrl + Z`** | `Undo` (30 niveaux sur le graphe) |
| **`Cmd/Ctrl + Shift + Z`** | `Redo` |
| **`Cmd/Ctrl + R`** | `Rename Current Preset` |
| **`Cmd/Ctrl + Shift + R`** | `Rename Current Scene` |
| **`Cmd/Ctrl + L`** | Basculer **`Live View`** (`SCENES` / `LOOPER`) |
| **`Cmd/Ctrl + F`** | Basculer **`Fullscreen`** |
| **`Cmd/Ctrl + M`** | **`MIDI Learn`** *(dans une fenêtre de module / plugin)* |
| **`Cmd/Ctrl + Q`** | `Quit` (avec vérification *Unsaved Changes*) |
| **`Cmd/Ctrl + Molette`** | Zoom du canevas (`40 % – 160 %`) |
| **`Échap` (`Esc`)** | Quitter l'accordeur plein écran (restaure `SCENES`/`LOOPER`), ou quitter le plein écran, ou fermer un zoom `Pedalboard` / dialogue |
