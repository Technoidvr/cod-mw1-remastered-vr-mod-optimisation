# Optimisations OptiLord (MWII) portées dans MWR VR (MW1)

Ce document liste ce qui a été repris d'OptiLord v0.1.0 → v0.7.0 (le fork perf
d'Overlord pour MW2CR, dossier `..\OptiLord-Lab`) dans cette copie de MWR VR
Beta 11, et ce qui a été volontairement laissé de côté.

Méthode : fusion 3 voies commit par commit (`git merge-file`), base = Overlord
Beta 8 (`7e9a725`), « theirs » = chaque commit perf d'OptiLord, « ours » = MWR
Beta 11. Les conflits ont été résolus à la main en gardant le code propre à MWR
(DXVK/Vulkan, demi-cadence, cabine AC-130, réglages MWR). L'état d'origine est
le commit `MWR-VR Beta 11 source snapshot (baseline)` du dépôt git local : `git
diff HEAD` montre exactement le portage.

> MWR a bifurqué d'Overlord vers la **Beta 6** (14/10/2026). Plusieurs
> optimisations OptiLord reposent sur des briques Beta 7/8 absentes de MWR ; voir
> « Non portées ».

## Portées

### Compilation
- Release : `optimize "Speed"` + `/Oi /Ot /Ob3 /Gw /arch:AVX2` (WPO toujours
  désactivé : `/GL-`, `/LTCG:OFF`). RelWithDebInfo : `/Oi /Ot /Gw /arch:AVX2`.
  **Le binaire exige désormais un CPU AVX2** (Intel Haswell 2013+, AMD Zen / Excavator+).
- Corrections de compatibilité toolset v145 (`operator""_sig`, ombrage de noms dans les tests).

### Mémoire / PE
- `lazy_storage.hpp` (`lazy_box`, `lazy_array`) : gros tableaux `thread_local`
  alloués à la demande (sondes, census GPU, timeline d'effets, guide de chambrage,
  debug de rechargement, candidats d'usage natif, capture HUD). Réduit la taille
  de l'image et le modèle TLS copié à chaque création de thread.

### CPU / D3D11 (thread backend/Present)
- `engine_stereo_eye_resources.cpp` : cache négatif `cache.foreign`, masque des
  étages SRV touchés, dirty-checks avant `OMSetRenderTargets*`/`*SetShaderResources`/
  `CSSetUnorderedAccessViews`, validation rapide des cibles par paire, table de
  ressources surveillées (seqlock) pour que le streaming de textures n'invalide
  plus le cache, une seule synchro de cache par lot de SRV.
- `engine_stereo_owner_pass.cpp` : cache de validation COM par œil dans
  `end_view()`, census de draw-list uniquement si `vr_debugViewProbes`,
  `OMGetRenderTargets` seulement pour les cibles d'affichage, clonage direct
  dans `output.records`, portée de validation de l'arène dynamique réutilisée par vue.
- `engine_stereo_dynamic_arena.*` : `validation_scope` (moins de `K32QueryWorkingSetEx`).
- `engine_stereo_renderer.cpp` : plus de `get_device_snapshot()` (mutex + 3 AddRef/Release)
  par `R_SetRenderTarget` ; sondes de requêtes court-circuitées après le bootstrap.
- `engine_stereo_pointer_cache.hpp`, `output_merger`, `execution`, `draw_indexed` :
  tables à adressage ouvert puissance de 2 et chemins rapides sans observateur ;
  `copy_draw` de la capture HUD armé seulement pendant la capture.
- `engine_stereo_resource_ops.cpp` : chemin rapide sans observateur pour les 8
  opérations ressources (pas de `_ReturnAddress()` ni d'événement de 80 octets).
- `desktop_mirror.cpp` : plus de `GetDevice()` par frame, `IsIconic` sans verrou.
- `native_hud_capture.cpp` : états D3D11 immuables mis en cache, compteurs relaxed.
- `spatial_panel_renderer.*` : métadonnées de textures en cache, une seule
  command list au lieu de deux dans `draw_layers()`, flous 4/9 taps au lieu de 9/25.
- `native_render_session.cpp` : pas de requête COM `texture_uses_device()`
  redondante dans `copy_eye()`.
- `database.cpp` : taille de fichier calculée une fois à l'ouverture, accès aux
  handles bnet protégés par mutex.

### Runtime XR et cadence
- Requêtes `requested_enabled()` / `applied_enabled()` / `poll_capture()` sans
  verrou (atomiques) : le thread frontend ne se bloque plus derrière le thread
  Present qui tient `mutex_` pendant `xrWaitFrame`.
- Résolution timer 1 ms (`timeBeginPeriod(1)`) — profite aussi au `sleep_until`
  de `vr_halfRate`. **La hausse de priorité `ABOVE_NORMAL` du processus et des
  threads Present/frontend d'OptiLord a été retirée** après des micro-coupures en
  jeu avec DXVK : elle peut affamer les threads Vulkan de DXVK et les workers du jeu.
- VSync du miroir bureau désactivée (`SyncInterval = 0`) tant que la session VR tourne.
- OpenXR : `XR_EXT_performance_settings` (CPU/GPU `SUSTAINED_HIGH`) si disponible,
  format de swapchain `R11G11B10_FLOAT` prioritaire (moitié de bande passante
  pour les copies d'yeux ; le chemin Vulkan/DXVK garde RGBA16F faute de mapping),
  extension cylindre activée seulement si supportée.
- Blit OpenXR : `CopyResource` direct quand source et swapchain correspondent,
  command lists de blit mises en cache.

### Nouveaux réglages (launcher → Basiques → Performance, 9 langues)
| Dvar | Défaut | Effet |
| --- | --- | --- |
| `vr_renderScale` | 100 % (50–120 %) | Résolution de rendu de la scène par œil, sans toucher HUD/menus ni la swapchain. `vr_reinit` ou redémarrage. |
| `vr_sharpening` | 0 % | Netteté FidelityFX CAS 5 taps en espace linéaire (utile avec une échelle < 100 %). Immédiat. |
| `vr_hiddenAreaMesh` | activé | `XR_KHR_visibility_mask` : les coins invisibles des lentilles sont tamponnés en profondeur (reverse-Z) pour ne pas être ombrés. Immédiat. |
| `vr_scopeRenderMode` | `on` | `thermal_only` / `off` remplacent la passe 3D supplémentaire des lunettes par un zoom dans le même œil (gros gain CPU/GPU en visée). |

### Scripts
- `killfeed/__init__.lua`, `killfeed_ducking.gsc`, `vr_gameplay/__init__.lua` :
  plus de closures recréées à chaque dégât, sorties anticipées, caches GSC.

## Non portées (et pourquoi)
- **Réutilisation des ombres soleil** (v0.2, v0.7) : `engine_stereo_sun_shadow.*`
  n'existe pas dans MWR (arrivé en Overlord Beta 8). Le port demanderait de
  retrouver les contrats natifs H1 (atlas, cascades, cibles 26–29).
- **Anneau triple tampon + correctif de famille périmée** (v0.7) : ils servent le
  pipeline OpenXR par familles de vues d'Overlord Beta 8, absent de MWR.
  `pair_count` reste à 2 (pas de VRAM supplémentaire sans bénéfice).
- **`texture_diagnostics.cpp`** (v0.1) : fichier absent de MWR.
- **Sondes `wait_timing`** : diagnostic Beta 7 absent de MWR ; les verrous
  restent des `std::lock_guard` simples.
- Synchro collision roomscale (v0.2) : nécessite la physique/prédiction roomscale Beta 7+.
- Identité OptiLord, rebranding du launcher (conservé aux couleurs MWR VR).

## Installeur
`python tools/build_installer.py Release` produit `build/dist/MWR-VR-Setup.exe`,
`MWR-VR-Uninstall.exe` et `MWR-VR-Beta-11.zip` (installation manuelle). L'installeur
C# de MWR (détection Steam/Battle.net) reçoit les protections de l'installeur OptiLord :
- **Manifeste** `mwr-vr-install-manifest.txt` : à la mise à jour, les fichiers de
  l'ancienne version absents de la nouvelle sont supprimés (pas de versions
  mélangées). Seules les entrées du manifeste sont supprimées : fichiers du jeu,
  `players2`, profils, `console.log`, `diagnose` ne sont jamais touchés. Anciens
  binaires de debug (`overlord-debug.exe`, `overlord.pdb`…) retirés.
- **Chemins sûrs** : pas de `..`, de chemin absolu, de jonction/lien symbolique,
  ni de fichier protégé du jeu ; écriture via fichier temporaire puis échange.
- **Désinstalleur** copié dans le dossier du jeu et enregistré dans Paramètres >
  Applications ; il supprime aussi le raccourci et l'entrée seulement s'ils
  pointent vers ce dossier.
- Ligne de commande : `/silent [/target <dossier>] [/noregister]`,
  `/uninstall [/silent] [/target <dossier>]`. Un argument inconnu arrête tout
  (code 3) ; une désinstallation silencieuse n'agit jamais sur un dossier détecté.
- Textes en français, anglais et coréen.

## Adaptations propres à MWR faites pendant le portage
- `render_eyes()` (un seul `Flush()` pour la paire au lieu d'un par œil) : la
  rétention d'œil par prédiction d'Overlord Beta 8 n'existe pas dans MWR, donc le
  Flush est toujours fait une fois par paire ; la cabine AC-130 passe aussi par
  `render_eyes()`. `settle_eye()` remet `drawn` à zéro.
- Ajouts minimaux de la Beta 8 nécessaires au code porté : `texture_extent.hpp`
  (même limite 16384 que `ui_texture_limits`) et `eye_projection::valid()`.
- `texture_blit` garde la limite MWR 8192 ; OpenXR garde le binding Vulkan (DXVK).

## Correctif après test en jeu (01/12/2026)
Symptôme : micro-coupures en mission, puis le personnage n'avance plus tant que
le stick n'est pas relâché. Cause du blocage : toute coupure > 150 ms désarmait le
déplacement, qui exigeait un retour au neutre (`controller_locomotion.hpp`,
`controller_component.cpp`). Désormais une coupure jusqu'à 500 ms garde le stick
armé (un échantillon périmé ne déplace jamais le joueur) ; pause, perte de focus,
recentrage et coupures plus longues exigent toujours le neutre. Test ajouté dans
`tests/vr/controller_input_tests.cpp` (échoue sur la Beta 11 d'origine, passe ici).

## Vérification faite
- `overlord.exe` Release (v145, x64) compile sans erreur ni avertissement.
- Tests hors casque : `vr-d3d11-eye-resource-isolation-probe`,
  `vr-d3d11-output-merger-probe` (inclut le tampon de profondeur reverse-Z du
  masque), `vr-d3d11-resource-ops-probe` : **PASS**.
- `vr-d3d11-gpu-census-probe` et `ui-script-modules-tests` échouent **à
  l'identique sur la Beta 11 d'origine** (arène FX dynamique ; titre produit
  attendu « Overlord ») : échecs préexistants.
- Non exécutables, déjà cassés dans la Beta 11 : les tests smoke runtime
  (`mock`, `no-loader`, `desktop-mirror`, `probe-core`) ne lient pas les modules
  MWR (Vulkan, cabine, demi-cadence) ; `vr-killfeed-audio-tests` attend le
  compilateur GSC H2.

## À valider en casque
Rien n'a été mesuré en jeu. Règle du Lab : une mesure avant/après au même endroit
(mêmes réglages, sondes coupées). Points à surveiller en priorité :
1. Format `R11G11B10_FLOAT` : couleurs/HDR correctes dans les deux yeux et le miroir (et en mode DXVK, le copy-ring s'aligne désormais sur `RGBA16F`).
2. `vr_hiddenAreaMesh` : aucun pixel noir visible au bord ; si H1 n'efface pas la
   profondeur à 0 (reverse-Z), le tampon ne s'applique simplement pas.
3. `vr_scopeRenderMode`, `vr_renderScale`, `vr_sharpening` sur une mission avec lunette.
4. Mode DXVK (`vr_dxvk`) et `vr_halfRate` toujours fonctionnels.

## Ajouts gameplay OptiLord (`1c386c5`, 02/12/2026) — Holsters d'épaule doubles & zones de gâchette
- **Holsters d'épaule doubles (`left_back` / `right_back`)** : deux emplacements indépendants gauche/droite (chaque épaule range et dégaine une arme à deux mains indépendamment), avec `vr_holsterBackWidth` (0,10–0,40 m, défaut 0,20 m, exposé dans le launcher en 9 langues). Conserve les spécificités MWR (`vr_pistolHolsterSide` pour le côté par défaut, pile LIFO pour l'overflow, et compatibilité AC-130 dans `air_support.cpp`).
- **Zones de gâchette & préhension élargies** : résolution en trois passes (`resolve_holster_hit` / `resolve_holster_draw` : torse exact → torse tolérant +4 cm → tête seule), priorité à l'arme tenue ou visée (`world_interaction.cpp` garde l'hystérésis +0,35 m / +8° en conservant `riding::shift` MWR), et relâchement automatique du support lors d'une saisie de chargeur vers la taille/poche munition (`trigger_reload_reach`).
- **Haptique multi-zones au survol (`zone_readiness` / `holster_feedback.hpp`)** : impulsions distinctes pour taille (85 Hz), épaule (115 Hz), torse/équipement (155 Hz) et poche munition (195 Hz) avec hystérésis d'entrée/sortie.

## Ajouts OptiLord v0.8.0 (02/12/2026)
- **Correctif désynchronisation de pose OpenXR (`head_pose_bridge.{hpp,cpp}`, `engine_stereo_bridge.{hpp,cpp}`, `openxr_runtime.cpp`)** :
  `queue_prediction(N+1)` met désormais la pose en attente (`stage_tracking_pose`) tant que la paire `N` est active, puis la promeut exactement lors du passage de `engine_stereo_bridge` vers `N+1` ou dans `promote_queued()` (supprime le jitter violent / double vision ATW dès qu'on passe légèrement sous le rafraîchissement cible).
- **Garde temporel sur `pending_presents >= 4` (`openxr_runtime.cpp`)** :
  avec le miroir bureau sans VSync (`SyncInterval = 0`), l'abandon de frame monde exige maintenant un temps écoulé réel `>= max(50 ms, 4 * predictedDisplayPeriod)`.
- **Alignement format copy-ring DXVK (`openxr_runtime.cpp`)** :
  `try_arm_native()` suit désormais `RGBA16F` lorsque la swapchain OpenXR est en `RGBA16F` (cas DXVK/Vulkan), évitant une conversion shader superflue par œil.
- **Hot-paths CPU & lissage (`openxr_runtime.cpp`, `map_patches.cpp`, `scheduler.cpp`, `scripted_sequences.cpp`, `scripted_arms_runtime.cpp`, `mounted_turret.cpp`, `ladder_scene.cpp`)** :
  `prepare_frame()` et `head_pose_bridge::is_enabled()` sans verrou, écriture conditionnelle dans `map_patches.cpp`, déphasage des boucles `scheduler::loop()` (>= 50 ms), fast-path `has_publication` + cache `Dvar_FindVar` et index `entity_index[4000]` sur les échelles.
- **Outils & tests disponibles** :
  - Capture A/B : `vr_perfStart` / `vr_perfMark slow` / `vr_perfStop` → `tools/analyze_region_capture.py` (export `pairs.csv`), `tools/compare_region_captures.py` et `LOD_TEST_FR.md`.
  - Télémétrie console : `vr_status` (vérifier `empty=` proche de 0 sous les baisses de FPS), test rotation tête sous VDXR (72/90 Hz, SSW Off) et tolérance stick 500 ms.
  - Installateur 1-clic régénéré dans `build/dist/` : `MWR-VR-Setup.exe`, `MWR-VR-Uninstall.exe` et `MWR-VR-Beta-11.zip`.
