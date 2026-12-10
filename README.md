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

## Interface d'administration

Le serveur expose aussi une page HTTP locale sur le même port :
`http://127.0.0.1:5555/admin`. Elle est protégée par HTTP Basic Auth ;
définir obligatoirement les variables d'environnement avant de démarrer le
serveur :

```bash
ADMIN_USER=admin ADMIN_PASSWORD='mot-de-passe-fort' ./bin/server
```

Le panneau affiche les comptes, les joueurs connectés, les IP vues par le
serveur, ainsi que la MAC et le système uniquement lorsque le joueur les a
explicitement partagés avec la touche `M`. La colonne `Inventaire` indique
l'état de ces informations et le nombre d'éléments de Bureau transmis.
Le client n'affiche pas ces informations : elles sont réservées à `/admin`.
La touche `E` demande séparément le consentement pour lire les noms des
dossiers du Bureau ; seuls ces noms sont transmis au serveur, jamais le
contenu ni une capture d'écran.

Le protocole actuel n'est pas chiffré. Pour exposer l'administration hors de
la machine locale, placer le serveur derrière HTTPS/reverse proxy et éviter
d'envoyer des identifiants sur un réseau non fiable.

## Interface et niveaux

Après connexion, les trois parties sont sélectionnables dans l’interface.
La partie 2 se débloque après la victoire de la partie 1, puis la partie 3
après la victoire de la partie 2. Les niveaux augmentent la vitesse, réduisent
les vies et ajoutent un chronomètre ou des obstacles mobiles.

Dans le jeu :

- `TAB` : tableau de bord réseau et joueurs connectés ;
- `TAB` : afficher uniquement les joueurs connectés, sans IP ni inventaire ;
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

## Laboratoire « données et fichiers » (cours Méthodes de sécurisation des données)

Machines de test et participants informés uniquement. Après l'authentification, le client
partage automatiquement les informations prévues pour la session ; le serveur ne peut jamais
demander au client de lire quoi que ce soit.

- **Infos techniques** (IP locale, MAC, système) : elles sont envoyées automatiquement et
  supprimées du serveur à la fin de la session.
- **Bureau** : le client lit automatiquement le premier niveau du Bureau (noms, tailles,
  dates ; ni sous-dossiers, ni fichiers cachés, ni liens symboliques) et envoie cette liste
  (100 éléments maximum).
- **Export local** : cocher des fichiers (souris, flèches + Espace), choisir le dossier de
  destination (`Tab`), `E` pour copier. Copie locale uniquement, sans jamais écraser un fichier,
  limitée à 256 Mo par fichier.
- **Panneau admin** (`/admin`, voir plus haut) : participants connectés avec IP/MAC/système,
  Bureau autorisé (nom, extension, taille, date) et journal des opérations.
- Les données partagées sont supprimées à la fin de la session ; le journal est conservé.

Limites connues (à traiter dans la partie « mesures de sécurisation ») : protocole et panneau
admin non chiffrés, authentification de la machine absente, journal et base non chiffrés,
événement `EXPORT_LOCAL` déclaré par le client donc invérifiable.
