# NBT Diagnostic — prototype QNX (lecture seule par défaut)

Objectif : lire les DTC des calculateurs BMW via la passerelle ZGW, depuis le
réseau interne accessible au HU_NBT, et — uniquement sur demande explicite —
effacer ces DTC.

- **Mode par défaut : lecture seule.** Le programme n'envoie que
  `19 02 FF` (ReadDTCInformation / reportDTCByStatusMask).
- **Mode `--clear` : effacement.** Il envoie `14 FF FF FF`
  (ClearDiagnosticInformation) et ne s'exécute qu'après saisie manuelle de
  `EFFACER`, uniquement sur les calculateurs qui ont un défaut réel, puis
  relit chaque calculateur pour vérifier.
- Aucun codage, aucune routine d'actionneur, aucun autre service d'écriture.

## Compatibilité observée sur cette voiture

- HU : `HU_NBT`, QNX 6.5.0 x86.
- ZGW : `169.254.68.87:6801`.
- Le HU_NBT est joignable en SSH à `169.254.199.99`.
- Depuis le NBT, `ping 169.254.68.87` répond.
- Le port TCP 6801 depuis le NBT reste à valider avec le client ci-dessous.
- E-Sys a fourni la liste actuelle des 29 adresses diagnostiques, intégrée dans
  `src/hsfz_dtc_scan.c`. `0x16` (ASA) est absent : il ne répond pas sur ce
  véhicule.

## Compilation

```sh
qcc -V4.4.2,gcc_ntox86 -O2 -Wall -o hsfz_dtc_scan hsfz_dtc_scan.c -lsocket
```

Nécessite le QNX SDP 6.5.0 x86 sous licence (voir plus bas).

## Utilisation

```sh
./hsfz_dtc_scan                 # scan complet, lecture seule
./hsfz_dtc_scan -a 0x64         # un seul calculateur (adresse ou nom : PDC)
./hsfz_dtc_scan -l              # liste des adresses connues
./hsfz_dtc_scan -t 3000         # délai de réponse par trame (ms)

./hsfz_dtc_scan -a PDC -c       # efface les DTC du PDC, après confirmation
./hsfz_dtc_scan -c              # efface les DTC de tous les calculateurs en défaut
./hsfz_dtc_scan -c -y           # idem sans confirmation (à éviter)
```

Codes de retour : `0` succès, `1` opération partielle ou annulée, `2` erreur
d'usage.

## Statuts DTC

Le programme sépare deux catégories, avec le masque `0xAF` (bits 0, 1, 2, 3, 5
et 7) déjà utilisé par `diag_pousse.ps1` :

- `DEFAUT` : au moins un bit de `0xAF` → défaut actif, mémorisé ou confirmé.
- `non teste` : statut `0x00`, `0x40` ou `0x50` → DTC supporté mais test non
  exécuté ou non confirmé. **Ce n'est pas une panne.** Sans ce filtrage, le
  ZGW afficherait 34 lignes pour zéro défaut.

## Sécurité de l'effacement

`--clear` est volontairement contraignant :

1. Un scan complet est toujours fait d'abord, pour montrer ce qui sera effacé.
2. Seuls les calculateurs ayant au moins un DTC `DEFAUT` sont ciblés.
3. Il faut taper `EFFACER` en majuscules (sauf `-y`, déconseillé).
4. Chaque calculateur est relu après l'effacement ; un défaut restant est
   signalé et le code de retour passe à `1`.

Points d'attention :

- L'effacement est **irréversible** : l'historique des défauts, les compteurs et
  les snapshots (kilométrage, dates) sont perdus.
- Effacer avant réparation ne sert à rien : le défaut revient au cycle suivant.
- L'effacement réinitialise les moniteurs de readiness (utile ou gênant selon le
  cas, notamment pour un contrôle technique).
- `HU_NBT` `B7F8E5` (protection anti-altération) peut être refusé par l'unité
  (`NRC 0x22` / `0x31`) : c'est normal, le refus est affiché tel quel.
- Ne jamais effacer pendant que le véhicule roule ou que l'alimentation est
  instable.

## État du prototype

`src/hsfz_dtc_scan.c` est le cœur diagnostic en ligne de commande. Il ouvre une
connexion HSFZ par calculateur et envoie uniquement `19 02 FF` en mode normal.
Il affiche les DTC bruts et leurs octets de statut. Les calculateurs qui ne
répondent pas sont signalés sans interrompre le scan, et le récapitulatif
rappelle qu'un calculateur muet n'est pas un calculateur sans défaut.

Ce n'est pas encore une page iDrive : il faut le SDK QNX 6.5 x86 et les
bibliothèques HMI de cette unité pour compiler/intégrer une page native.
L'environnement de développement actuel ne contient pas le SDK. Le code n'est
donc **pas compilé ni testé sur le NBT**.

## Corrections apportées à cette version

- `SIGPIPE` ignoré : un calculateur qui coupe la connexion ne tue plus le
  programme en plein scan.
- `connect()` non bloquant avec `select` et délai réel : plus de gel si le ZGW
  ne répond pas (indispensable pour un appel depuis l'IHM).
- Filtrage des statuts `0xAF` : les DTC « supportés non testés » ne sont plus
  présentés comme des défauts.
- Vérification de l'adresse source de chaque trame de réponse.
- `errno` sauvegardé avant `close()` : les messages d'erreur ne sont plus faux.
- Libellé corrigé : `availability` au lieu de `status-mask` (c'est bien le
  `statusAvailabilityMask` UDS).
- Ajout de `--clear`, `--yes`, `--addr`, `--timeout`, `--list`, du récapitulatif
  et des codes de retour.

## Limites connues

- Les noms de DTC nécessiteront une base de libellés BMW ; le prototype affiche
  les codes hexadécimaux et les statuts.
- Une connexion TCP par calculateur (29 connexions) : simple et sans réponse
  périmée, mais plus lent qu'une connexion réutilisée.
- Sortie texte uniquement : l'IHM devra consommer une structure ou un fichier,
  pas parser `stdout`.
- `0x00` (JBBF) ne répond pas à `19 02 FF` : chaque scan perd le délai de
  réponse sur cette adresse.
- Le scan peut prendre jusqu'à environ une minute selon les calculateurs
  absents ou qui ne répondent pas (réduire avec `-t`).
