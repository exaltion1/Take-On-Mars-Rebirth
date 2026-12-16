# Contribuer à Take On Mars: Rebirth

Rebirth est un projet communautaire coordonné par **EXALBOR**. Tu peux aider avec du code, un bug bien reproduit, une mesure en mission ou une vérification d’équivalence avec le moteur original.

## Choisir une contribution

| Si tu veux aider sur… | Commence ici |
| --- | --- |
| Le runtime x86, le scheduler ou le multicœur | [TKOMCore](engine/TKOMCore/README.md) et ses tests dans `engine/TKOMCore/tests/` |
| Le chargement et la restauration des options natives | [TKOMAttach](integration/README.md) et le code du lanceur dans `launcher/` |
| Les FPS, les threads et les diagnostics | Le HUD dans `hud/` et le journal des workers décrit ci-dessous |
| Le moteur Enforce, Bullet ou la VM | Les relevés dans `reverse-engineering/` et les profils binaires dans `research/` |
| Le worker auxiliaire x64 | [TKOMWorker64](memory/TKOMWorker64/README.md) |

Une bonne première contribution est un correctif autonome, accompagné du test qui reproduit le problème. Pour une intégration native, commence par un traitement que tu peux tester sur des données privées.

## Compiler et tester

Utilise Windows, PowerShell, MSVC avec les outils x86 et x64, et le Windows SDK. Les scripts de build contiennent des chemins MSVC locaux à adapter si ton installation diffère. Pour les essais en jeu, utilise ta propre installation Steam de Take On Mars.

Depuis le dossier `TKOM-Modernization` :

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\engine\TKOMCore\build.ps1 -Architecture x86 -OutputTag contribution
powershell -NoProfile -ExecutionPolicy Bypass -File .\integration\build.ps1 -OutputTag contribution
powershell -NoProfile -ExecutionPolicy Bypass -File .\launcher\build.ps1 -OutputTag contribution
```

Le premier script compile TKOMCore et exécute ses tests x86. Les sorties sont isolées dans `builds/`. Ajoute `-RunNativeEngineTests` au premier script pour tester les routines originales sur des données privées. Ce mode utilise le dossier du jeu parent et exige les empreintes exactes prises en charge. Pour reconstruire le bundle local complet avec les mods déjà extraits dans `TKOM-Rebirth/workshop-source/`, lance `..\TKOM-Rebirth\Build-BundledLauncher.ps1 -OutputTag contribution-bundle`.

## Prouver ce qui change

- **Correctif fonctionnel** — indique le scénario, les étapes de reproduction, le résultat attendu et le résultat obtenu.
- **Optimisation** — compare avec et sans l’option dans la même mission, avec les mêmes réglages et la même caméra. Indique la durée, le temps par image et le nombre de tâches natives exécutées. Sépare les gains du banc de tests des mesures en jeu.
- **Raccordement natif** — décris la version du moteur, les entrées, les sorties, la durée de vie des données, l’ordre observable et le chemin de restauration. Garde les accès aux objets Enforce sur leur thread propriétaire tant que leur déplacement n’est pas validé.
- **Multicœur** — lance le bundle avec `--multicore` pour essayer le tri adaptatif. Le journal `%LOCALAPPDATA%\TKOM-Rebirth\Logs\workers-<PID>.log` donne les noms Windows, les TID, le temps CPU et les tris natifs effectivement terminés par worker. Un worker démarré peut être au repos.

## Proposer ta modification

Ouvre une branche et propose une pull request ciblée. Donne le résultat des tests, les limites connues et la marche à suivre pour désactiver l’option si nécessaire. Pour un plantage, un extrait du journal et le code d’erreur sont plus utiles qu’une capture d’écran seule. Retire les chemins personnels, identifiants Steam et autres données privées de ce que tu partages.

Garde les binaires Steam, les archives Workshop et les sauvegardes hors des commits. Ajoute les sources et les tests nécessaires à ta contribution. Indique ton pseudo dans la pull request si tu souhaites être crédité et précise la provenance des éléments tiers que tu proposes.
