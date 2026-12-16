# Take On Mars: Rebirth V7 tester


*A new life for a forgotten game.*

Projet communautaire expérimental maintenu par **EXALBOR**. Rebirth vise à réduire le temps par image de Take On Mars en conservant le rendu et les règles de simulation du jeu original.

[Contribuer](TKOM-Modernization/CONTRIBUTING.md) · [Historique local](docs/HISTORIQUE.md)

## État du projet

Le lanceur Windows charge TKOMCore x86 après vérification de la version du jeu. Le double-clic demande le HUD, les tris multicœurs adaptatifs, la VM, le rendu et la physique expérimentale. Le profil `--classic` ignore le runtime et le HUD. Le nombre de workers présents ne prouve pas qu’ils calculent des tâches.

Les essais en mission confirment l’exécution du rendu instancié et de la VM. La réduction des appels de dessin et la résolution parallèle de chaînes restent à démontrer dans la base de test. Aucun gain global de FPS garanti.

## Compiler les sources sans le jeu

Sous Windows avec PowerShell, MSVC x86 et x64 et le SDK Windows 10 ou 11, ouvrir un terminal à la racine du dépôt. Les scripts ciblent Visual Studio Community 18 et Windows Kits 10. Adapter les chemins MSVC si nécessaire.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\Test-Source.ps1
```

Cette commande compile le runtime et exécute ses tests autonomes, puis compile le lanceur, le HUD et l’assistant d’intégration. Les sorties locales dans `TKOM-Modernization/builds/` sont ignorées par Git. Le lanceur compilé seul ne contient pas les modules embarqués.

## Tester avec le jeu

Une copie Steam compatible de Take On Mars est requise. Pour les tests natifs, placer les deux dossiers du projet à côté de TKOM.exe, puis lancer depuis ce répertoire avec une sauvegarde de test.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\TKOM-Modernization\engine\TKOMCore\build.ps1 -Architecture x86 -RunNativeEngineTests
```

Pour assembler localement le lanceur complet, le script [Build-BundledLauncher.ps1](TKOM-Rebirth/Build-BundledLauncher.ps1) exige aussi les sources locales des deux extensions dans `TKOM-Rebirth/workshop-source/2464570565` et `TKOM-Rebirth/workshop-source/2464631627`. Ces contenus tiers sont exclus. Ne pas publier de bundle sans autorisation des titulaires des droits.

## Où travailler

| Composant | Sources |
|---|---|
| Runtime, ordonnanceur, VM, Bullet, rendu | [TKOMCore](TKOM-Modernization/engine/TKOMCore/src/) |
| Tests de référence | [Tests natifs](TKOM-Modernization/engine/TKOMCore/tests/) |
| Lancement et intégration | [Launcher](TKOM-Modernization/launcher/) et [TKOMAttach](TKOM-Modernization/integration/) |
| Mesures à l’écran | [HUD](TKOM-Modernization/hud/) |
| Recherche | [Contrats natifs](TKOM-Modernization/reverse-engineering/) et [diagnostics graphiques](TKOM-Modernization/graphics/) |
| Prototype séparé | [Worker64](TKOM-Modernization/memory/TKOMWorker64/) |

Les notes techniques historiques décrivent parfois des versions antérieures.

Projet indépendant, sans affiliation avec Bohemia Interactive. Le jeu et les extensions restent la propriété de leurs auteurs respectifs. Aucune licence générale de redistribution des sources n’a été choisie pour cet export.
