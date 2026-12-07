# SMALL MAZE

Jeu de labyrinthe en C/SDL2 avec serveur TCP, authentification SQLite,
sessions, classement des parties et niveaux progressifs.

## Compilation locale

Dépendances Debian/Ubuntu :

```bash
sudo apt update
sudo apt install build-essential libsdl2-dev libsodium-dev libsqlite3-dev pkg-config
```

Compilation :

```bash
make -B
```

Lancement du serveur, dans un premier terminal :

```bash
./bin/server
```

Lancement du client, dans un deuxième terminal :

```bash
./bin/vari
```

Depuis un autre ordinateur du réseau local, remplacer `127.0.0.1` par l’IP
du serveur et lancer le serveur ainsi :

```bash
./bin/server 5555 0.0.0.0
./bin/vari 192.168.1.25 5555
```

## Interface et niveaux

Après connexion, les trois parties sont sélectionnables dans l’interface.
La partie 2 se débloque après la victoire de la partie 1, puis la partie 3
après la victoire de la partie 2. Les niveaux augmentent la vitesse, réduisent
les vies et ajoutent un chronomètre ou des obstacles mobiles.

Dans le jeu :

- `TAB` : tableau de bord réseau et joueurs connectés ;
- `M` : demander le partage de la MAC locale ;
- `E` : explorer uniquement les dossiers du Bureau après confirmation ;
- `L` : se déconnecter ;
- `ECHAP` : quitter.

## Déploiement Docker sur Render

Le dépôt contient un `Dockerfile` qui compile le serveur C. Render fournit la
variable `PORT`; le serveur l’utilise automatiquement et écoute sur
`0.0.0.0`, comme l’exige un Web Service Render.

### Création du service

1. Pousser le projet sur GitHub ou GitLab.
2. Dans Render, choisir **New > Web Service** et connecter le dépôt.
3. Choisir l’environnement **Docker**.
4. Laisser le chemin du Dockerfile : `./Dockerfile`.
5. Choisir une région et un plan.
6. Ajouter éventuellement cette variable :

   ```text
   DB_PATH=/var/data/smallmaze.db
   ```

7. Si la base doit survivre aux redéploiements, ajouter un disque persistant
   monté sur `/var/data`. Sans disque persistant, la base placée dans `/tmp`
   peut être perdue lors d’un redéploiement ou redémarrage.
8. Déployer et consulter les logs Render. Le serveur doit afficher une ligne
   similaire à :

   ```text
   SMALL MAZE serveur pret sur 0.0.0.0:10000
   ```

### Limite réseau importante

Le serveur actuel parle TCP brut avec le client SDL. Un Web Service Render
expose principalement un port HTTP via son proxy ; son URL `onrender.com` ne
doit donc pas être considérée comme un port TCP public direct pour
`net_client.c`.

Deux usages sont possibles :

- déployer le serveur Render comme service interne pour d’autres services
  Render du même environnement ;
- conserver le serveur TCP sur un VPS, une machine de laboratoire ou un
  hébergeur qui fournit une adresse TCP publique.

Pour rendre le jeu accessible depuis Internet avec Render, il faudra adapter
le protocole client-serveur vers WebSocket ou HTTPS, puis déployer un service
HTTP compatible. Le Dockerfile fourni sert surtout à compiler et vérifier le
serveur sur Render, et à préparer cette évolution.

Références officielles :

- https://render.com/docs/web-services
- https://render.com/docs/docker
- https://render.com/docs/environment-variables
