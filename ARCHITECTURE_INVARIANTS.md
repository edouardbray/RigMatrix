# RigMatrix — Architecture & Invariants Critiques (v2.3.2.10+)

> **Objectif de ce document :** Conserver la mémoire technique exacte des mécanismes critiques du moteur de scènes, de la sérialisation XML (`.rigmatrix`), du mapping MIDI et de l'audio/UI afin d'éviter toute régression lors des futures évolutions.

---

## 1. Gestion des Presets, Scènes & `Scene Revert` (`MainComponent.cpp`)

### A. Snapshots complets par scène (`NodeSnapshotState`)
* **Contenu d'une scène :** Chaque `<SCENE>` mémorise indépendamment :
  * Les paramètres DSP complets (`state` Base64 + `params`) des **modules locaux uniquement**.
  * L'état de bypass (`byp`), les assignations CC/FAMC (`bypassCC`, `famcBlockId`, `famcXY`).
  * Le câblage complet (`<SCONN>`) et les modifiers locaux (`<SMODIFIER>`).
  * La position visuelle `(x, y)` de chaque bloc sur le canevas (`hasPos = true`).
* **Modules Globaux (`S/O` & `GLB`) :** Leur état DSP (`state`), couleur et modifiers (`<MODIFIER>`) appartiennent au **Rig global** et ne sont **jamais** restaurés ni écrasés par un changement de scène (`if (!isGlobalNode)`).

### B. Règle d'or du chargement direct d'une scène (`loadPresetFromMemory`)
* **Problème résolu (`PC3 -> PC2 -> PC1`) :** Lorsqu'on arrive sur un preset directement sur une scène `initSc > 0` (ex. Scène 2) via MIDI PC Map, `Scene 1` (`idx = 0`) doit être initialisée une première fois afin que ses connexions et états soient correctement préparés si l'utilisateur bascule ensuite vers `Scene 1`.
* **Piège en mode `Scene Revert = OFF` (`sceneRevert == false`) :** Pendant ce passage technique transitoire par `recallScene(0)`, `recallScene()` croirait que l'utilisateur quitte `initSc` (`targetIdx != currentScene`) et capturerait un faux brouillon de `Scene 1` dans `tempLiveScenesByPreset[initSc]`.
* **Invariant obligatoire dans `loadPresetFromMemory()` :**
  1. Remapper les UIDs dans `pr.scenes` **ET** dans `tempLiveScenesByPreset[activeP]` à la fin de `loadGraphFromXml()`.
  2. Effacer `lastAppliedPluginState` pour les nœuds locaux du preset rappelé afin de garantir que `recallScene(initSc)` réapplique 100 % des états mémorisés en brouillon.
  3. **Fermer les yeux uniquement autour de `recallScene(0)`**, puis **rouvrir les yeux avant `recallScene(initSc)`** :
     ```cpp
     if (initSc != 0) {
         bool prevRev = matrixStore.sceneRevert;
         matrixStore.sceneRevert = true;   // Ferme les yeux pendant l'init technique de Scene 1
         recallScene (0);
         matrixStore.sceneRevert = prevRev; // Rouvre les yeux avant d'ouvrir la vraie scène cible
     }
     matrixStore.currentScene = initSc;
     recallScene (initSc);                 // Lit tempLiveScenesByPreset si Scene Revert = OFF
     ```

### C. Comportement MIDI PC Map & `Revert All`
* **Pas de rechargement destructeur sur double PC :** Envoyer deux fois le même PC en `Scene Revert = OFF` appelle simplement `recallScene(clampedS)` (ne recharge jamais le preset depuis le disque).
* **CC Système `Revert All Scenes` (`revertAllCC = 18` par défaut) :** Purge `tempLivePresetGraphs[0..127]`, `tempLiveScenesByPreset[0..127]` et `lastAppliedPluginState.clear()`, recharge le graphe sauvegardé du preset actif et rappelle la scène active (`recallScene(0)` si `curS != 0`, puis `recallScene(curS)`).

---

## 2. Sérialisation XML (`.rigmatrix`) & Prévention de l'Inflation

### A. Stockage unique des Blocs Globaux (`<RIG_GLOBAL>`)
* **Problème résolu (explosion à 15–23 Mo) :** Dupliquer l'état Base64 de plugins lourds (ex. `Ampbox` = 22 Ko) dans les 128 `<PRESET_DATA>` et dans chaque `<NSTATE>` faisait exploser la taille du fichier et figeait `Cmd+S`.
* **Architecture actuelle (`saveModuleState` / `loadModuleState`) :**
  * Chaque bloc Global (`globalSpilloverId > 0`) est écrit **une seule fois** à la racine de `<MATRIX_CORE>` dans `<RIG_GLOBAL ... state="..." .../>`.
  * Dans `<PRESET_DATA>`, les blocs globaux sont allégés (attribut `state` et enfants `<PLUGIN>` retirés).
  * Dans `<NSTATE>`, `state` et `params` ne sont écrits **que pour les modules locaux** (`!isGlobalOrIo`).
  * Au chargement (`loadModuleState`), `<RIG_GLOBAL>` réinjecte automatiquement les définitions complètes en mémoire (100 % rétrocompatible avec les anciens `.rigmatrix`).

### B. Dédoublonnage strict des `<MODIFIER>` et `<SMODIFIER>`
* **Problème résolu (49 184 `<SMODIFIER>`) :** En mode `Scene Revert = OFF`, les modifiers orphelins (`mNode == nullptr`) étaient re-fusionnés à chaque cycle dans `recallScene()`.
* **Invariants obligatoires :**
  * Dans `recallScene()` : n'ajouter un `scMod` dans `mergedMods` **que** si `mNode != nullptr && !RigBlockComponent::isNodeGlobalRig(mNode)`.
  * Dans `saveModuleState()` et `loadModuleState()` : dédoublonner systématiquement par clé composite `uid:param:ch:cc:famcBlk:famcXY` et exclure les UIDs de blocs globaux des `<SMODIFIER>`.

---

## 3. Stabilité Audio, Plugins Tiers & Interface (macOS / Windows)

* **Restauration d'état VST3 / AU (`applyPluginStateSmoothly`) :** Appeler uniquement `proc->setStateInformation(stateData.getData(), (int) stateData.getSize())`. **Ne jamais** rappeler `params[i]->setValueNotifyingHost(...)` en boucle juste après `setStateInformation()`, car cela déclenche les callbacks internes des plugins multi-canaux / AudioUnits (ex. `CAE3+`, `SilverJubileePreamp`) et réinitialise leurs réglages.
* **Protection `AudioUnitReset` (`syncAudioChannelsFromDevice`) :** Ne jamais appeler `mainGraph.prepareToPlay(sr, bs)` si `sr`, `bs`, `numIn` et `numOut` n'ont pas réellement changé (évite le crash `AudioUnitReset` dans `Mercurial Ampbox.component` lors des notifications système macOS).
* **Tuner Flottant (`tunerWindow`) :** En mode `GRAPH` et `PEDALBOARD`, `setTunerEngaged(true)` affiche `canvasTunerOverlay` dans une `DocumentWindow` native `alwaysOnTop` (par-dessus toutes les fenêtres VST3/AU), tandis que `LIVE VIEW` conserve l'affichage plein écran intégré. Fermeture via `TUNER`, `CC Tuner`, `Échap` ou croix rouge (`callAsync`).

---

## 4. Pool Anti-Crash des Plugins Retirés (`ownerPreset = -999` & `tryRecycleRetiredPlugin`)

### A. Pourquoi on ne détruit jamais un plugin VST3/AU à chaud en cours de session
* **Problème résolu (crashs Native Instruments, Mercuriall, etc.) :** Détruire (`delete`) une instance de plugin VST3/AU (et son destructeur de DLL/bundle) pendant que l'application tourne ou pendant un `Undo` / suppression de bloc déclenchait des crashs dans les threads internes de certains plugins tiers (notamment Native Instruments).
* **Architecture mise en place (`GraphCanvas.h` & `MainComponent.cpp`) :**
  * **Suppression visuelle & audio uniquement :** Lorsqu'un utilisateur clique sur la croix rouge d'un bloc VST3/AU sur le canevas, le bloc est déconnecté du graphe, sa fenêtre éditeur éventuelle est fermée, son CPU est mis en sommeil, et sa propriété `ownerPreset` est passée à **`-999`** (état *"Retired / Mis en réserve"*).
  * **Filtrage strict :** Partout dans le moteur (`waveEngine.rebuildSchedule()`, `captureCurrentScene()`, `serializeCurrentGraphToXml()`, `GraphCanvas`), tout nœud avec `ownerPreset == -999` est ignoré (invisible et 0 % CPU).
  * **Recyclage instantané (`tryRecycleRetiredPlugin`) :** Si l'utilisateur ré-ajoute le même plugin (ou fait `Undo`), `tryRecycleRetiredPlugin()` cherche d'abord une instance `ownerPreset == -999` ayant la même `PluginDescription` (`isDuplicateOf`), réinitialise ses propriétés (`x`, `y`, `ownerPreset`, `pooledUid`, `bypassCC = -1`, `famcBlockId = 0`, couleur) et la remet dans le graphe **sans jamais recharger la DLL/Component ni instancier de nouveau plugin**.
  * **Libération propre uniquement à la fermeture du Concert ou de l'application :** `clearPresetPluginPool()` (qui détruit réellement les nœuds `ownerPreset >= 0` ou `-999`) n'est appelé que lorsque l'audio et le MIDI sont totalement coupés (`~MainComponent()`, `triggerNewRig()`, ou `loadModuleState()` lors de l'ouverture d'un autre `.rigmatrix`).
  * **Protection stricte de la réserve `-999` :** Dans `loadGraphFromXml()` (`localNodesToRemove`) et `loadPresetFromMemory()`, tout nœud ayant `ownerPreset == -999` doit être **explicitement ignoré** afin qu'il ne soit jamais détruit ni réattribué lors d'un changement de preset.
  * **Restauration d'usine propre au recyclage (`factoryPluginStates`) :** Lors de la première instanciation à neuf d'un plugin VST3/AU, son état binaire initial (`getStateInformation`) est mémorisé en RAM dans `factoryPluginStates[fileOrIdentifier]` (0 octet écrit sur disque). Lors du recyclage via `tryRecycleRetiredPlugin()`, cet état d'usine est restauré en un seul appel `setStateInformation()` (avec repli sur `getDefaultValue()` si le plugin provient d'un `.rigmatrix` déjà configuré).

---

## 5. Pool de Pré-Chargement des Presets (`prewarmAllConfiguredPresets`)

### A. Pourquoi tous les plugins du Rig sont chargés au démarrage
* **Problème résolu (latence & micro-coupures au changement de preset) :** Charger un plugin VST3/AU (ex. *AmpliTube*, *Ampbox*, *Kontakt*) à la volée pendant un concert prend entre 300 ms et 3 secondes, bloque le thread principal et provoque des coupures audio.
* **Architecture mise en place (`MainComponent::prewarmAllConfiguredPresets`) :**
  * **Chargement séquentiel au démarrage :** Dès l'ouverture d'un fichier `.rigmatrix` (ou après un réordonnancement dans le *Setlist Manager*), `prewarmAllConfiguredPresets()` parcourt les 128 presets configurés et instancie **tous** leurs modules locaux en mémoire avec une barre de progression (`SplashOverlay`), sans bloquer l'interface.
  * **Identification par double UID :** Chaque nœud pré-chargé reçoit un `nodeID.uid` physique unique dans `mainGraph` (`0x40000000u + p * 256 + ...`), tandis que ses propriétés conservent **`ownerPreset = p`** et **`pooledUid = uid`** (son identifiant logique dans le XML).
  * **Filtrage temps réel (`waveEngine.activePresetFilter`) :** Le moteur audio (`ParallelWaveProcessor`) n'exécute que les nœuds dont `ownerPreset == activePresetFilter` (plus les blocs globaux `S/O` / `GLB`). Les plugins des 127 autres presets restent chauds en RAM à **0 % de CPU**.
  * **Rappel instantané (`loadGraphFromXml`) :** Lors d'un changement de preset sur scène, `loadGraphFromXml()` retrouve instantanément les instances déjà prêtes en mémoire via `(ownerPreset == activeP && pooledUid == oldUid)`, sans jamais recréer d'instance ni relire le disque.

---

## 6. Stage Network & FOH Sync (`StageNetworkSyncEngine`)

### A. Isolation & Rôles
* **Isolation cryptographique par groupe :** Chaque groupe (*Band*) est isolé via le hachage combiné de son **Band Name (SSID)** et de sa **Passphrase (PSK)** (`SipHash-2-4`). Deux groupes sur le même réseau local ne se voient pas et ne peuvent pas se perturber.
* **Rôle Master / Slave :**
  * Un seul **Master** actif par groupe (élection et bascule manuelle via `Promote Master` / `Step Down`, avec priorité configurable `1 = plus haute`).
  * **Mode Régie / FOH multi-groupes :** Lorsqu'un poste active plusieurs groupes simultanément (ou force le mode FOH), il devient **Slave strict** (promotion Master bloquée) et bloque par défaut le MIDI entrant de la scène (`allowMidiInFoh = false`).

### B. Modes de Transport & Profils de Latence
* **Unicast (Défaut — 100 % Plug & Play) :** Fonctionne sur n'importe quel switch Gigabit standard (jusqu'à **8 Slaves audio**, `2..8 ch`).
* **Multicast (Live Stage LAN uniquement) :** Utilise le groupe IP `239.255.x.y` et requiert un switch manageable avec **IGMP Snooping + IGMP Querier** (automatiquement désactivé sur Wi-Fi et sur les profils TV/Home). Permet un **nombre illimité de Slaves**, des résolutions **16-bit PCM, 24-bit PCM ou 32-bit Float**, et un bus audio jusqu'à **32 canaux** (`Net In 1..32` / `Net Out 1..32`).
* **3 Profils de Jitter Buffer :**
  * `Live Stage` (`~4–6 ms`) : Jeu sur scène en temps réel.
  * `TV / Video Sync` (`~45 ms`, buffer `512`) : Diffusion synchronisée vidéo/studio.
  * `Home Audio / CPL` (`350–1000 ms`, buffer `1024`) : Diffusion multiroom longue distance / CPL.

### C. Compatibilité Sample Rate & Tranches Fixes de Retour Audio (`Slave -> Master`)
* **Gestion intelligente du Sample Rate (SR) :** Si un Slave possède un matériel bloqué à un SR différent du Master (ex. `44,1 kHz` vs `88,2 kHz`), l'audio est coupé pour ne pas consommer de slot audio, mais il reste connecté en **Clock BPM + MIDI Sync uniquement** (affiché en blanc avec pastille rouge et `(44.1k)` dans la sidebar du Master).
* **Tranches fixes de 8 canaux pour le Retour Audio (`Slave -> Master`) :**
  * Le Master contrôle depuis sa sidebar droite le nombre de canaux de retour accordés à chaque Slave (`Ret: OFF / 2 / 4 / 6 / 8 ch`, max 8 Slaves).
  * Chaque Slave autorisé dispose d'une **tranche fixe de 8 ports virtuels** (`[NomSlave] In 1..8` sur le Master, `Return Out 1..8` sur le Slave) verrouillée en session même si le Slave passe `Offline` ou `Ret: OFF (Not used)`, garantissant que le câblage du graphe ne se décale jamais.
  * La purge manuelle des tranches inactives se fait uniquement via les boutons dédiés **`Reset Band Slots`** / **`Reset Return Slots`**.
### D. Alignement des Blocs Multi-Paquets & Authentification Prioritaire
* **Synchronisation multi-paquets (`isLastChunk`) :** Lorsqu'un bloc audio dépasse la taille d'un datagramme UDP (ex. `8 ch` en 24-bit ou `32 ch` en Multicast), `TemplatedAudioRingBuffer::pushMulti()` ne doit avancer `writePos` **que sur le dernier fragment du bloc (`isLast == true`)**, garantissant un alignement au sample près entre tous les canaux.
* **Vérification cryptographique avant bascule de rôle :** Dans `StageNetworkSyncEngine::run()`, la signature `SipHash-2-4` doit être vérifiée **avant** toute modification de `isMasterRole` (`otherWins`) ou mise à jour des clés de session `sipK0 / sipK1`.

---

## 7. File MIDI Temps Réel, Sécurité des Sauvegardes & CCs Réservés

* **File MIDI Multi-Producteurs sans Auto-Blocage (`MidiOutputMerger`) :**
  * `juce::SpinLock` n'étant pas réentrant, `sendMessage()` et `sendFamcMessage()` appellent `flushLocked()` (sans re-verrouiller `lock`) lorsqu'ils tiennent déjà `lock`.
  * Les threads temps réel / arrière-plan en cas de contention poussent dans une file circulaire protégée par un `queueLock` dédié (`enqueueFromBackgroundThread`), vidée à la fois lors des envois UI et à 60 Hz dans `MainComponent::timerCallback()`.
* **Sauvegarde Atomique Vérifiée (`bool saveConcertToFile`) :** `runWithSaveCheck()` ne déclenche `proceedAction()` (fermeture ou chargement d'un autre rig) **que** si `saveConcertToFile()` retourne `true`.
* **Libération des CCs Système Réservés (`loadModuleState`) :** Au chargement d'un `.rigmatrix`, tout `bypassCC` de module en conflit avec un CC système réservé (ex. `CC 18` *Revert All*, *Tuner*, *Tap*, *Save Scene/Preset*) est automatiquement réinitialisé à `-1` avec affichage d'une alerte listant les modules concernés.
* **Compensation de Latence Dynamique (`audioProcessorChanged`) :** Un changement de latence signalé par un plugin (`details.latencyChanged`) déclenche un recalcul asynchrone du graphe (`waveEngine.rebuildSchedule()`) uniquement lorsque `waveEngine.pdcEnabled` est actif.

---

## 8. Protocole SysEx Axe-Fx II (FAMC / MFC-101 / RJM)

### A. Architecture & En-tête SysEx Fractal
* **Format des trames :** `F0 00 01 74 <modelId> <cmd> [payload...] <checksumXOR> F7` (avec checksum XOR sur 7 bits `& 0x7F` couvrant tous les octets depuis `F0` jusqu'à la fin du payload).
* **Isolation des ports dédiés :** Les ports sélectionnés dans *Axe-Fx II Dedicated MIDI Ports* (`famcMidiInId` / `famcMidiOutId`) sont exclus du *Soft-Thru* et isolés du routage MIDI général afin d'éviter toute boucle SysEx avec le pédalier.

### B. Règle Volontaire d'Exposition des Blocs (`isNodeExposedToFamc`)
* **Modules audio non câblés volontairement exclus :** Lors de la construction du snapshot des blocs actifs (`sendFamcBlocksMapOnly` & `syncAllSlotsToController`), un module audio qui n'est relié à aucun câble dans le graphe (`wiredNodeUIDs.count(uid) == 0`) est **volontairement ignoré** et n'est pas déclaré au pédalier (permettant de garder des blocs en réserve hors chaîne sur le canevas sans allumer de switchs inutiles sur le pédalier).
* **Exception explicite pour les `MIDI Message Block` (`MidiMessageProcessor`) :** Un bloc MIDI n'ayant par nature pas de câblage audio, il échappe à ce filtre (`if (dynamic_cast<MidiMessageProcessor*>(n->getProcessor()) != nullptr) return true;`) et reste **toujours déclaré et synchronisé** avec le pédalier dès qu'un `famcBlockId` lui est attribué.

### C. Commandes & Synchronisation Bidirectionnelle
* **État des Blocs & X/Y (`cmd 0x0E`) :** Transmet la liste des `famcBlockId` exposés dans le preset actif avec leur état Bypass/Active et X/Y (`famcXY`), complétée par le resync différé à `75 ms` (`syncGeneration`) lors d'un basculement de groupe exclusif.
* **Nom du Preset & Scène (`cmd 0x0F` & `0x29`) :** Envoie le nom sur 32 caractères ASCII 7-bit (concaténant *Preset + Scene* lorsque `useCustomPcMap` est actif) suivi du numéro de scène `0..7`.
* **Accordeur Déporté & Heartbeat (`cmd 0x0D` & `0x10`) :** Diffusion des données de note/cents/Hz vers l'écran du pédalier lorsque le Tuner est actif, et pulsation `0x10` périodique.

* **Asservissement optionnel d'un `MIDI Message Block` à un bloc maître (`midiFollowGlobalId` / `midiFollowLocalUid`) :**
  * Par défaut (`midiFollowGlobalId == 0 && midiFollowLocalUid == 0`), un bloc MIDI reste **toujours exposé** au pédalier FAMC, même sans câble audio.
  * Lorsqu'il est rattaché à un bloc maître via **`Link to Block (FAMC)`** (actif uniquement en mode `SyncFAMC`, affiché par le badge `-> NomDuBloc` sur la ligne de `Ren`), `isNodeExposedToFamc()` vérifie si le bloc maître possède au moins un câble actif dans la scène courante (`wiredNodeUIDs`). Si le bloc maître est décâblé, le bloc MIDI disparaît automatiquement du snapshot FAMC (`0x0E`).
  * Si le bloc MIDI est lui-même Global (`globalSpilloverId > 0`), son rattachement `midiFollowGlobalId` est sauvegardé dans **`<RIG_GLOBAL>`** et propagé immédiatement à tous les presets configurés.

---

## 9. `LOOPER6`, Horloge Unifiée, `BackingTrack` & `LiveStageView` (`v2.3.3.12`)

### A. Horloge Commune & Signatures Rythmiques
* **`MasterTempoEngine::timeSigNum` / `timeSigDen` :** Atomiques publiés par `ClickProcessor` (quand `!isDrivenByTrack`) et par `BackingTrackProcessor`, lus par `MasterTempoEngine::getPosition()` et par `Looper6Processor` (`beatScale` exact en `3/4`, `4/4`, `5/4`, `6/8`, `7/8`, etc.).
* **Verrouillage `ClickProcessor` ↔ `Looper6Processor` :** Sans Backing Track (`!isDrivenByTrack`), `MasterTempoEngine::advanceBlock(numSamples)` s'exécute **avant** le graphe. Les deux modules compensent donc **`- (double) numSamples * beatsPerSample`** sur `tempoPtr->ppqPosition` pour partager un temps 1 strictement identique (0 sample d'écart). **Ne jamais découpler `ClickProcessor` de `ppqPosition`.**
* **`SectionSyncBus` (`RigMatrixEngine.h`) :** Synchronisation bidirectionnelle au sample exact entre `BackingTrackModule.h` (mode `Loop` crossfade 4 ms + tags `None / A / B / C / D`) et `Looper6Processor`. Un changement de section attend la fin de la boucle en cours et bascule les deux simultanément.

### B. Bypass Synchronisé (`SyncedBypassProcessor`) & Avance Fantôme
* **Interface `SyncedBypassProcessor` (`RigMatrixEngine.h`) :** Évite toute inclusion circulaire avec `LooperModule.h`. `ParallelWaveProcessor` identifie `sn.isLooper6 = (sn.syncedBypass != nullptr)` et force **`isSpilling = (sn.spilloverEnabled && spillByp && !sn.isLooper6)`** afin que `LOOPER6` ne passe **jamais** en veille CPU `silentSamples` (même en `S/O`).
* **Mute lissé 5 ms :** En `BYP` / `S/O`, `Looper6Processor::processBlock()` continue toute sa logique d'horloge, de `playPos`, d'enregistrement/overdub et de transitions `A/B/C/D` ; seule la sortie audio est multipliée par `bypassMuteGain` (rampé via `fadeStep`).
* **Avance fantôme silencieuse (`StateStopped` / `StateArmedPlay`) :** Les pistes arrêtées continuent d'avancer `sl.playPos` (et `wsolaPlayPosFrac` si WSOLA actif, sans calcul de grains) afin que la grille maître, le curseur de référence et la parité des mesures restent exacts même piste mutée.
* **Alignement de phase (`alignPlayPosToActiveTrackOrBar` & `alignPlayPosToBarOne`) :**
  * Reprise `PLAY` / `StateArmedPlay` : s'aligne sur la plus longue autre piste de la section (y compris `StateStopped` / `StateArmedPlay`) via `recordedBars`, ou conserve son propre curseur fantôme si elle est seule sur la section.
  * Retour sur une section (`commitSectionSwitch`, ex. `B` vide → `A`) : projette chaque slot sur sa **mesure 1**, calé sur la phase courante du Click.

### C. WSOLA Keep-Pitch Automatique (Zéro UI / Zéro Allocation)
* **Fast path 0 % CPU :** Si `std::abs (bpm - sl.recordedBpm) < 0.05`, lecture directe bit-à-bit.
* **Paramètres validés :** Grains **64 ms** (`wsolaHop = 32 ms`), table Hann pré-calculée en `prepareToPlay()`, complémentarité stricte **`wB = 1.0f - wA`**, rayon de recherche **`±13 ms`** (couvre Mi grave jusqu'à ~77 Hz), corrélation normalisée décimée par pas de 4 sur 16 ms, pénalité douce `-0.25f` sur la couture `cand + wsolaGrainLen > len`.
* **Métadonnées par slot :** `recordedBpm`, `recordedBars` et `recordedBarQuarters` enregistrés dans `finalizeRecordedLoop()` (préservés par `Auto Pocket`). **Ne jamais recalculer `loopBars` depuis le BPM courant lorsque `recordedBars > 0`.**
* **Protection Overdub :** Tant que `|bpm - recordedBpm| >= 0.05`, l'overdub est proprement bloqué pour éviter de corrompre l'alignement ou l'Undo.

### D. Pré-Capture, Grâce 180 ms & `Auto-Rec` Anti-Frottement (`"LPR9"`)
* **Pré-allocations obligatoires dans `prepareToPlay()` :**
  * `preCapL` / `preCapR` : buffer circulaire continu **`4,0 s`**.
  * `recPreCapL` / `recPreCapR` : **`2,0 s`** par piste (couvre toute levée jusqu'à une demi-mesure à 60 BPM en 4/4). `capturePreCapSnapshot()` reste borné aux **150 ms les plus récentes** (`(preCapWritePos - copyN + i + preCapFrames) % preCapFrames`).
  * `MatrixMixerProcessor::scratchOut` : pré-alloué dans `prepareToPlay()` (`std::max (4096, maxSamples * 2)`), aucun `setSize()` dans `processBlock()`.
* **Grâce humaine 180 ms (`!autoRecEnabled`) :** Démarre/ferme immédiatement si `posInBarSamples <= graceSamples` sans attendre une mesure entière (sans double collage de `recPreCap` en fin de boucle).
* **`Auto-Rec` (`autoRecEnabled = false` par défaut) :** Passe-bande 1er ordre **`120 Hz → 2,5 kHz`**, enveloppe `5 ms`, hystérésis `0.7f`, maintien `45 ms` (LED verte `autoRecSignalValid`, libellé `WAIT...`).
  * Attaque `onsetPosInBar <= barSamples / 2` : remonte strictement au temps 1 courant (zéro mesure vide).
  * Attaque `onsetPosInBar > barSamples / 2` : mode `Beat 1` attend le temps 1 suivant ; mode `+ Pickup` capture uniquement la levée dans `recPreCapL/R` et démarre la boucle pile sur le temps 1 (`finalizeRecordedLoop` autorise `pc <= recLen / 2`).

### E. État Binaire, MIDI Map & `LiveStageView`
* **Chaîne rétrocompatible :** `"LPR6"` → `"LPR7"` (`monoInputMode`, `trackOutputPair`, `trackPan`) → `"LPR8"` (`barSyncPlayStart`) → **`"LPR9"`** (`autoRecEnabled`, `autoRecPickupMode`, `autoRecThreshDb`). Toujours ajouter une nouvelle extension magic en fin de flux sans modifier les blocs précédents.
* **MIDI & Contrôles exposés :** Canal `MIDI Ch` (défaut 16), **`Omni` et canal `System` de RigMatrix exclus**. Deux paramètres exposés avec *soft-takeover* (`selTrkVol`, `selTrkPan`). Alerte `juce::NativeMessageBox` en cas de conflit de canal au chargement du Rig.
* **Modale `MIDI Map` (`MapPanel`) :** Labels dynamiques gérés par `juce::OwnedArray<juce::Label>` + `inner.removeAllChildren()` (jamais `deleteAllChildren()`), et dialog suivi par `juce::Component::SafePointer<juce::DialogWindow> midiMapDialog` fermé dans `~Editor()`.
* **`LiveStageView` (`SCENES` / `LOOPER`) :** Instance dédiée `embeddedLooperEditor` (indépendante d'une éventuelle fenêtre flottante `PluginWindow`). **Invariant de durée de vie :** `liveView.clearEmbeddedLooper()` doit être appelé avant toute suppression de nœud (`onBeforeNodeRemoved`, `clearPresetPluginPool`, rechargement preset/graphe, `loadRigFromXml`, `newRig`), à la sortie de la Live View et dans `~MainComponent()`.
