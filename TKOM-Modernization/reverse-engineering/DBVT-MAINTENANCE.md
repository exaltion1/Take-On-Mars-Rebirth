# Rééquilibrage de l'arbre fixe Bullet

## Cible confirmée

Dans la version retail validée par SHA-256 (`TKOM.exe` + `Enforce3_ltcg.dll`), le code à l'adresse relative `0x32F190` met à jour le broadphase Bullet. La première branche calcule le travail de l'arbre dynamique. La seconde branche, autour de `0x32F1BB`, calcule le budget de l'arbre fixe à partir du nombre de feuilles, du budget fixe et du travail restant, puis appelle la routine native `0x34BF80`.

À RVA `0x32F1CC`, `C1 FA 05` est `sar edx, 5`, utilisé dans le calcul du budget fixe. Le réglage expérimental le remplace par `C1 FA 07`. Le correctif réduit d'environ un facteur quatre la part variable des passes par appel. La correction d'arrondi et le minimum d'une passe restent en place; le compteur de travail restant continue donc de décroître et la routine native conserve le retrait/réinsertion des feuilles. Le travail est étalé sur davantage d'appels. Une maintenance moins fréquente peut toutefois détériorer temporairement l'arbre et rendre les requêtes broadphase plus coûteuses.

## Intégration et restauration

`TKOMCore` vérifie le profil retail exact, le chemin du module mappé, les bornes PE, puis les trois octets attendus avant toute écriture. Le runtime rend temporairement la page inscriptible et compare-échange atomiquement uniquement l'octet immédiat `0x32F1CE`; l'opcode et la longueur de l'instruction ne changent pas. Un appel concurrent lit donc le décalage d'origine ou le nouveau décalage, sans instruction partiellement écrite. TKOMCore sérialise ses propres demandes, vide le cache d'instructions et revérifie les trois octets. Les états inconnus ou les octets déjà modifiés par un autre outil sont refusés.

Dans `TKOMAttach`, `dbvt on`, `dbvt off` et `dbvt status` contrôlent cette option. Une sortie normale du helper restaure `C1 FA 05` avant de libérer sa référence TKOMCore. Une fin forcée du helper ne peut pas garantir cette restauration; fermer le jeu rend alors l'image mémoire originale au prochain lancement. Aucun fichier installé par Steam n'est modifié.

## Vérification effectuée

Le patch a été activé, lu comme actif, désactivé et relu comme restauré dans le processus officiel `TKOM.exe` au menu. Une fermeture normale de TKOMAttach avec le patch actif l'a également restauré avant déchargement; après réattachement, le runtime avait disparu et les octets retail étaient présents. Le chemin activé a été répété après le passage au compare-échange d'un octet. Les tests x86 vérifient les empreintes, les octets du fichier et le refus d'activation hors processus compatible.

La scène de jeu n'a pas été chargée pendant cette validation. L'exécution du bloc de rééquilibrage en mission et l'effet sur les temps d'image ne sont donc pas démontrés. Le patch reste désactivé par défaut; aucun gain de performance n'est revendiqué.
