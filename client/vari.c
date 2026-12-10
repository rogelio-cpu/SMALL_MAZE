/*
 * SMALL MAZE - petit jeu de labyrinthe en C avec SDL2
 *
 * Compilation :  gcc vari.c -o vari $(sdl2-config --cflags --libs)
 * Lancement   :  ./vari
 *
 * Tous les reglages (vitesse, points, vies, couleurs...) sont regroupes dans
 * la section "CONFIGURATION" juste en dessous : c'est la seule partie a modifier
 * pour changer la difficulte ou l'apparence du jeu.
 *
 * SMALL MAZE 2.0
 *   ETAPE 1 : ecran de connexion (identifiant / mot de passe, LOG IN / SIGN UP).
 *   ETAPE 2 : authentification aupres du serveur (server/server.c) via
 *             net_client.c ; nombre de joueurs en ligne dans le bandeau.
 *
 * Compilation (2.0) : make          (voir le Makefile)
 * Lancement  (2.0)  : ./bin/vari [adresse_serveur] [port]     defaut 127.0.0.1 5555
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdbool.h>
#include <time.h>
#include <math.h>

#ifdef _WIN32
#define strcasecmp _stricmp
#endif

#include <SDL2/SDL.h>

#include "net_client.h"
#include "system_info.h"
#include "desktop_explorer.h"

/* =========================================================================
 *                              CONFIGURATION
 * ========================================================================= */

/* ---- fenetre ---- */
#define WINDOW_TITLE   "SMALL MAZE"
#define MAZE_WIDTH     900      /* zone de jeu (les murs sont dessines pour 900x500) */
#define MAZE_HEIGHT    500
#define HUD_HEIGHT     110      /* bandeau d'infos sous le labyrinthe */
#define AUTO_PAUSE_ON_FOCUS_LOSS 1   /* 1 = pause auto si la fenetre perd le focus */
#define CONFIRM_QUIT   1             /* 1 = demander confirmation avant de quitter en pleine partie */

/* ---- deplacement ---- */
#define PLAYER_SPEED   2        /* pixels par tick : 1 = lent, 2 = normal, 3 = rapide... */
#define TICK_MS        16       /* duree d'un tick de jeu en ms (16 ms ~ 60 ticks/s) */
#define CONTINUOUS_MOVE 1       /* 1 = le carre avance tout seul (comme avant)
                                   0 = il avance seulement tant que la touche est maintenue */

/* ---- vies et points ---- */
#define START_LIVES              3     /* nombre de vies au depart */
#define COIN_POINTS              10    /* points par piece ramassee */
#define CRASH_PENALTY            20    /* points perdus quand on touche un mur */
#define WIN_BONUS                100   /* bonus fixe quand on atteint la sortie */
#define TIME_BONUS_MAX           500   /* bonus de temps maximal a l'arrivee */
#define TIME_BONUS_LOSS_PER_SEC  5     /* points de bonus perdus par seconde ecoulee */
#define COIN_SIZE                14    /* taille d'une piece en pixels */

/* ---- couleurs (r, g, b) ---- */
#define COLOR_EDGE    {0, 50, 40}
#define COLOR_YELLOW  {185, 200, 0}
#define COLOR_GREEN   {0, 200, 40}
#define COLOR_CYAN    {0, 255, 169}

/* =========================================================================
 *                        FIN DE LA CONFIGURATION
 * ========================================================================= */

#define WINDOW_W  MAZE_WIDTH
#define WINDOW_H  (MAZE_HEIGHT + HUD_HEIGHT)
#define MAX_COINS 64

/* ---- ecran de connexion ---- */
#define LOGIN_USER_MIN   3
#define LOGIN_USER_MAX   16
#define LOGIN_PASS_MIN   6
#define LOGIN_PASS_MAX   32
#define LOGIN_VISIBLE    17      /* nombre de caracteres affichables dans un champ */

/* nom du joueur connecte (affiche dans le bandeau) */
static char g_playerName[LOGIN_USER_MAX + 1] = "";

/* connexion au serveur */
static NetClient  g_net = NET_CLIENT_INIT;
static const char *g_host = "127.0.0.1";
static int        g_port = 5555;
static const char *g_difficulty = "NORMAL";
static int g_player_speed = PLAYER_SPEED, g_start_lives = START_LIVES;
static int g_crash_penalty = CRASH_PENALTY, g_time_limit_s = 0;
static bool g_dashboard = false;
static int g_unlocked_level = 1;
#define STATS_INTERVAL_MS 5000     /* heartbeat + mise a jour du nombre de joueurs */

typedef struct { Uint8 r, g, b; } Color;

static const Color PLAYER_COLOR  = {255, 0, 255};
static const Color HUD_BG_COLOR  = {18, 18, 28};
static const Color HUD_LINE      = {0, 255, 169};
static const Color TEXT_COLOR    = {230, 230, 230};
static const Color TITLE_COLOR   = {0, 255, 169};
static const Color SCORE_COLOR   = {255, 215, 0};
static const Color BTN_NORMAL    = {40, 60, 80};
static const Color BTN_HOVER     = {70, 110, 150};
static const Color BTN_BORDER    = {0, 255, 169};

/* ------------------------------ structures ------------------------------ */

typedef struct {
    int x, y, width, height;
} Rectangle;

typedef struct {
    Rectangle rect;
    Color color;
} Wall;

typedef struct {
    int x, y;
} Coin;

typedef enum {
    STATE_READY,      /* en attente du premier demarrage   */
    STATE_PLAYING,    /* partie en cours                   */
    STATE_PAUSED,     /* partie en pause                   */
    STATE_CRASHED,    /* mur touche, il reste des vies     */
    STATE_WON,        /* sortie atteinte                   */
    STATE_LOST        /* plus de vies                      */
} GameState;

typedef struct {
    GameState state;
    Rectangle player;
    int dirX, dirY;              /* direction : -1, 0 ou 1 */
    int score, bestScore;
    int lives;
    int coinsCollected;
    int timeBonus;
    Uint32 elapsedMs;            /* temps de jeu effectif (hors pause) */
    bool coinTaken[MAX_COINS];
    bool scoreReported;
    int level;
} Game;

/* ------------------------------ le labyrinthe ------------------------------ */

static const Rectangle PLAYER_START = {10, 10, 30, 30};

static const Wall walls[] = {
    /* bordures (haut, bas, gauche) */
    {{0,   0,   MAZE_WIDTH, 5},   COLOR_EDGE},
    {{0,   495, MAZE_WIDTH, 5},   COLOR_EDGE},
    {{0,   0,   5,          500}, COLOR_EDGE},

    /* murs jaunes */
    {{100, 0,   300, 60},  COLOR_YELLOW},
    {{0,   440, 200, 60},  COLOR_YELLOW},
    {{0,   150, 80,  180}, COLOR_YELLOW},
    {{640, 180, 120, 150}, COLOR_YELLOW},

    /* murs verts */
    {{360, 390, 180, 40},  COLOR_GREEN},
    {{600, 460, 250, 40},  COLOR_GREEN},
    {{640, 0,   120, 120}, COLOR_GREEN},
    {{160, 120, 600, 60},  COLOR_GREEN},

    /* murs turquoise */
    {{210, 240, 360, 40},  COLOR_CYAN},
    {{850, 200, 50,  300}, COLOR_CYAN},
    {{460, 330, 300, 60},  COLOR_CYAN},
    {{0,   330, 300, 60},  COLOR_CYAN},
    {{850, 0,   50,  120}, COLOR_CYAN},
};
#define NB_WALLS ((int)(sizeof(walls) / sizeof(walls[0])))

/* pieces a ramasser le long du parcours (coin haut-gauche de chaque piece) */
static const Coin coins[] = {
    {108, 93},  {108, 153}, {108, 213}, {348, 213}, {593, 213},
    {593, 308}, {458, 308}, {323, 308}, {323, 388}, {323, 443},
    {438, 443}, {558, 443}, {558, 418}, {688, 418}, {788, 418},
    {788, 308}, {788, 208}, {788, 148}, {868, 148},
};
#define NB_COINS ((int)(sizeof(coins) / sizeof(coins[0])))

/* boutons du bandeau (coordonnees dans la fenetre logique) */
static const SDL_Rect BTN_MAIN = {640, MAZE_HEIGHT + 38, 130, 32};
static const SDL_Rect BTN_QUIT = {780, MAZE_HEIGHT + 38, 105, 32};

/* ------------------------------ police bitmap 5x7 ------------------------------
 * Pas besoin de SDL_ttf : les caracteres sont dessines avec des petits carres.
 * Majuscules sans accents uniquement (les minuscules sont converties). */

typedef struct { char ch; Uint8 rows[7]; } Glyph;

static const Glyph FONT[] = {
    {'A', {0b01110,0b10001,0b10001,0b11111,0b10001,0b10001,0b10001}},
    {'B', {0b11110,0b10001,0b10001,0b11110,0b10001,0b10001,0b11110}},
    {'C', {0b01110,0b10001,0b10000,0b10000,0b10000,0b10001,0b01110}},
    {'D', {0b11110,0b10001,0b10001,0b10001,0b10001,0b10001,0b11110}},
    {'E', {0b11111,0b10000,0b10000,0b11110,0b10000,0b10000,0b11111}},
    {'F', {0b11111,0b10000,0b10000,0b11110,0b10000,0b10000,0b10000}},
    {'G', {0b01110,0b10001,0b10000,0b10111,0b10001,0b10001,0b01111}},
    {'H', {0b10001,0b10001,0b10001,0b11111,0b10001,0b10001,0b10001}},
    {'I', {0b01110,0b00100,0b00100,0b00100,0b00100,0b00100,0b01110}},
    {'J', {0b00111,0b00010,0b00010,0b00010,0b00010,0b10010,0b01100}},
    {'K', {0b10001,0b10010,0b10100,0b11000,0b10100,0b10010,0b10001}},
    {'L', {0b10000,0b10000,0b10000,0b10000,0b10000,0b10000,0b11111}},
    {'M', {0b10001,0b11011,0b10101,0b10101,0b10001,0b10001,0b10001}},
    {'N', {0b10001,0b11001,0b10101,0b10011,0b10001,0b10001,0b10001}},
    {'O', {0b01110,0b10001,0b10001,0b10001,0b10001,0b10001,0b01110}},
    {'P', {0b11110,0b10001,0b10001,0b11110,0b10000,0b10000,0b10000}},
    {'Q', {0b01110,0b10001,0b10001,0b10001,0b10101,0b10010,0b01101}},
    {'R', {0b11110,0b10001,0b10001,0b11110,0b10100,0b10010,0b10001}},
    {'S', {0b01111,0b10000,0b10000,0b01110,0b00001,0b00001,0b11110}},
    {'T', {0b11111,0b00100,0b00100,0b00100,0b00100,0b00100,0b00100}},
    {'U', {0b10001,0b10001,0b10001,0b10001,0b10001,0b10001,0b01110}},
    {'V', {0b10001,0b10001,0b10001,0b10001,0b10001,0b01010,0b00100}},
    {'W', {0b10001,0b10001,0b10001,0b10101,0b10101,0b11011,0b10001}},
    {'X', {0b10001,0b10001,0b01010,0b00100,0b01010,0b10001,0b10001}},
    {'Y', {0b10001,0b10001,0b01010,0b00100,0b00100,0b00100,0b00100}},
    {'Z', {0b11111,0b00001,0b00010,0b00100,0b01000,0b10000,0b11111}},
    {'0', {0b01110,0b10001,0b10011,0b10101,0b11001,0b10001,0b01110}},
    {'1', {0b00100,0b01100,0b00100,0b00100,0b00100,0b00100,0b01110}},
    {'2', {0b01110,0b10001,0b00001,0b00010,0b00100,0b01000,0b11111}},
    {'3', {0b11110,0b00001,0b00001,0b01110,0b00001,0b00001,0b11110}},
    {'4', {0b00010,0b00110,0b01010,0b10010,0b11111,0b00010,0b00010}},
    {'5', {0b11111,0b10000,0b11110,0b00001,0b00001,0b10001,0b01110}},
    {'6', {0b00110,0b01000,0b10000,0b11110,0b10001,0b10001,0b01110}},
    {'7', {0b11111,0b00001,0b00010,0b00100,0b01000,0b01000,0b01000}},
    {'8', {0b01110,0b10001,0b10001,0b01110,0b10001,0b10001,0b01110}},
    {'9', {0b01110,0b10001,0b10001,0b01111,0b00001,0b00010,0b01100}},
    {':', {0b00000,0b00100,0b00100,0b00000,0b00100,0b00100,0b00000}},
    {'-', {0b00000,0b00000,0b00000,0b11111,0b00000,0b00000,0b00000}},
    {'+', {0b00000,0b00100,0b00100,0b11111,0b00100,0b00100,0b00000}},
    {'/', {0b00001,0b00001,0b00010,0b00100,0b01000,0b10000,0b10000}},
    {'!', {0b00100,0b00100,0b00100,0b00100,0b00100,0b00000,0b00100}},
    {'.', {0b00000,0b00000,0b00000,0b00000,0b00000,0b00110,0b00110}},
    {',', {0b00000,0b00000,0b00000,0b00000,0b00110,0b00100,0b01000}},
    {'_', {0b00000,0b00000,0b00000,0b00000,0b00000,0b00000,0b11111}},
    {'*', {0b00000,0b00100,0b10101,0b01110,0b10101,0b00100,0b00000}},
    {'?', {0b01110,0b10001,0b00001,0b00010,0b00100,0b00000,0b00100}},
};
#define NB_GLYPHS ((int)(sizeof(FONT) / sizeof(FONT[0])))

static const Glyph *findGlyph(char c) {
    for (int i = 0; i < NB_GLYPHS; i++) {
        if (FONT[i].ch == c) return &FONT[i];
    }
    return NULL;   /* espace ou caractere inconnu : rien a dessiner */
}

static void setColor(SDL_Renderer *r, Color c) {
    SDL_SetRenderDrawColor(r, c.r, c.g, c.b, 255);
}

static void drawRoundedRect(SDL_Renderer *r, SDL_Rect rect, int radius, Color color) {
    if (radius < 1) { setColor(r, color); SDL_RenderFillRect(r, &rect); return; }
    if (radius * 2 > rect.w) radius = rect.w / 2;
    if (radius * 2 > rect.h) radius = rect.h / 2;
    setColor(r, color);
    for (int y = 0; y < rect.h; y++) {
        int inset = 0;
        if (y < radius) {
            int d = radius - y - 1;
            inset = radius - (int)sqrt((double)(radius * radius - d * d));
        } else if (y >= rect.h - radius) {
            int d = y - (rect.h - radius);
            inset = radius - (int)sqrt((double)(radius * radius - d * d));
        }
        SDL_Rect row = {rect.x + inset, rect.y + y, rect.w - 2 * inset, 1};
        SDL_RenderFillRect(r, &row);
    }
}

static void drawFilledCircle(SDL_Renderer *r, int cx, int cy, int radius, Color color) {
    setColor(r, color);
    for (int y = -radius; y <= radius; y++) {
        int width = (int)sqrt((double)(radius * radius - y * y));
        SDL_RenderDrawLine(r, cx - width, cy + y, cx + width, cy + y);
    }
}

static int textWidth(const char *text, int scale) {
    int n = (int)strlen(text);
    return n > 0 ? n * 6 * scale - scale : 0;
}

static void drawText(SDL_Renderer *r, int x, int y, int scale, const char *text, Color color) {
    setColor(r, color);
    for (const char *p = text; *p; p++) {
        const Glyph *g = findGlyph((char)toupper((unsigned char)*p));
        if (g) {
            SDL_Rect px[35];
            int n = 0;
            for (int row = 0; row < 7; row++) {
                for (int col = 0; col < 5; col++) {
                    if (g->rows[row] & (1 << (4 - col))) {
                        px[n++] = (SDL_Rect){x + col * scale, y + row * scale, scale, scale};
                    }
                }
            }
            if (n > 0) SDL_RenderFillRects(r, px, n);
        }
        x += 6 * scale;
    }
}

static void drawTextCentered(SDL_Renderer *r, int centerX, int y, int scale, const char *text, Color color) {
    drawText(r, centerX - textWidth(text, scale) / 2, y, scale, text, color);
}

/* ------------------------------ collisions ------------------------------ */

static int checkCollision(Rectangle a, Rectangle b) {
    return a.x < b.x + b.width  &&
           a.x + a.width  > b.x &&
           a.y < b.y + b.height &&
           a.y + a.height > b.y;
}

static bool hitsWall(Rectangle player) {
    for (int i = 0; i < NB_WALLS; i++) {
        if (checkCollision(player, walls[i].rect)) return true;
    }
    if (!strcmp(g_difficulty, "EXPERT")) {
        Rectangle moving = {300 + (int)((SDL_GetTicks() / 12) % 360), 195, 35, 35};
        if (checkCollision(player, moving)) return true;
    }
    return false;
}

static bool inRect(SDL_Rect r, int x, int y) {
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

/* ------------------------------ logique du jeu ------------------------------ */

static void resetGame(Game *g) {
    int best = g->bestScore;           /* le meilleur score survit aux parties */
    int level = g->level > 0 ? g->level : 1;
    memset(g, 0, sizeof *g);
    g->bestScore = best;
    g->level = level;
    g->state  = STATE_READY;
    g->player = PLAYER_START;
    g->lives  = g_start_lives;
}

static void finishGame(Game *g, GameState endState) {
    g->state = endState;
    g->dirX = g->dirY = 0;
    if (g->score > g->bestScore) g->bestScore = g->score;
}

/* bouton principal / touche espace : demarrer, pause, reprendre, continuer, rejouer */
static void mainAction(Game *g) {
    switch (g->state) {
        case STATE_READY:
        case STATE_PAUSED:
            g->state = STATE_PLAYING;
            break;
        case STATE_CRASHED:
            g->player = PLAYER_START;
            g->dirX = g->dirY = 0;
            g->state = STATE_PLAYING;
            break;
        case STATE_PLAYING:
            g->state = STATE_PAUSED;
            break;
        case STATE_WON:
        case STATE_LOST:
            if (g->state == STATE_WON) g->level++;
            resetGame(g);
            g->state = STATE_PLAYING;
            break;
    }
}

static const char *mainButtonLabel(const Game *g) {
    switch (g->state) {
        case STATE_READY:   return "DEMARRER";
        case STATE_PLAYING: return "PAUSE";
        case STATE_PAUSED:  return "REPRENDRE";
        case STATE_CRASHED: return "CONTINUER";
        default:            return "REJOUER";
    }
}

#if CONTINUOUS_MOVE
static void setDirection(Game *g, SDL_Scancode sc) {
    /* scancodes = position physique : WASD (QWERTY) = ZQSD (AZERTY) */
    switch (sc) {
        case SDL_SCANCODE_UP:    case SDL_SCANCODE_W: g->dirX =  0; g->dirY = -1; break;
        case SDL_SCANCODE_DOWN:  case SDL_SCANCODE_S: g->dirX =  0; g->dirY =  1; break;
        case SDL_SCANCODE_LEFT:  case SDL_SCANCODE_A: g->dirX = -1; g->dirY =  0; break;
        case SDL_SCANCODE_RIGHT: case SDL_SCANCODE_D: g->dirX =  1; g->dirY =  0; break;
        default: break;
    }
}
#else
static void readHeldDirection(const Uint8 *k, int *dx, int *dy) {
    *dx = *dy = 0;
    if (k[SDL_SCANCODE_UP]    || k[SDL_SCANCODE_W]) *dy = -1;
    else if (k[SDL_SCANCODE_DOWN]  || k[SDL_SCANCODE_S]) *dy = 1;
    else if (k[SDL_SCANCODE_LEFT]  || k[SDL_SCANCODE_A]) *dx = -1;
    else if (k[SDL_SCANCODE_RIGHT] || k[SDL_SCANCODE_D]) *dx = 1;
}
#endif

/* un tick de jeu (appele a intervalle fixe, uniquement hors pause) */
static void updateGame(Game *g, const Uint8 *keys) {
    if (g->state != STATE_PLAYING) return;

#if !CONTINUOUS_MOVE
    readHeldDirection(keys, &g->dirX, &g->dirY);
#else
    (void)keys;
#endif

    g->elapsedMs += TICK_MS;

    Rectangle previous = g->player;
    g->player.x += g->dirX * (g_player_speed + g->level - 1);
    g->player.y += g->dirY * (g_player_speed + g->level - 1);

    /* mur touche : penalite + une vie en moins */
    if (hitsWall(g->player)) {
        g->player = previous;          /* on reste colle au mur pour montrer l'impact */
        g->score -= g_crash_penalty;
        if (g->score < 0) g->score = 0;
        g->lives--;
        g->dirX = g->dirY = 0;
        if (g->lives <= 0) finishGame(g, STATE_LOST);
        else               g->state = STATE_CRASHED;
        return;
    }

    /* pieces */
    for (int i = 0; i < NB_COINS && i < MAX_COINS; i++) {
        if (g->coinTaken[i]) continue;
        Rectangle c = {coins[i].x, coins[i].y, COIN_SIZE, COIN_SIZE};
        if (checkCollision(g->player, c)) {
            g->coinTaken[i] = true;
            g->coinsCollected++;
            g->score += COIN_POINTS;
        }
    }

    /* sortie a droite : victoire */
    if (g->player.x + g->player.width >= MAZE_WIDTH) {
        int seconds = (int)(g->elapsedMs / 1000);
        g->timeBonus = TIME_BONUS_MAX - seconds * TIME_BONUS_LOSS_PER_SEC;
        if (g_time_limit_s && seconds > g_time_limit_s) {
            g->timeBonus = 0;
            finishGame(g, STATE_LOST);
            return;
        }
        if (g->timeBonus < 0) g->timeBonus = 0;
        g->score += WIN_BONUS + g->timeBonus;
        finishGame(g, STATE_WON);
    }
}

/* ------------------------------ affichage ------------------------------ */

static void drawButton(SDL_Renderer *r, SDL_Rect rect, const char *label, bool hover) {
    setColor(r, hover ? BTN_HOVER : BTN_NORMAL);
    SDL_RenderFillRect(r, &rect);
    setColor(r, BTN_BORDER);
    SDL_RenderDrawRect(r, &rect);
    drawTextCentered(r, rect.x + rect.w / 2, rect.y + (rect.h - 14) / 2, 2, label, TEXT_COLOR);
}

static void drawOverlay(SDL_Renderer *r, const Game *g) {
    if (g->state == STATE_PLAYING) return;

    SDL_Rect area = {0, 0, MAZE_WIDTH, MAZE_HEIGHT};
    SDL_SetRenderDrawColor(r, 0, 0, 0, 175);
    SDL_RenderFillRect(r, &area);

    char buf[64];
    int cx = MAZE_WIDTH / 2;

    switch (g->state) {
        case STATE_READY:
            drawTextCentered(r, cx, 150, 4, "SMALL MAZE", TITLE_COLOR);
            drawTextCentered(r, cx, 220, 2, "ATTEINS LA SORTIE A DROITE", TEXT_COLOR);
            drawTextCentered(r, cx, 250, 2, "RAMASSE LES PIECES POUR GAGNER DES POINTS", TEXT_COLOR);
            drawTextCentered(r, cx, 310, 2, "APPUIE SUR ESPACE POUR DEMARRER", SCORE_COLOR);
            break;
        case STATE_PAUSED:
            drawTextCentered(r, cx, 190, 4, "PAUSE", TITLE_COLOR);
            drawTextCentered(r, cx, 260, 2, "ESPACE OU P: REPRENDRE", SCORE_COLOR);
            break;
        case STATE_CRASHED:
            drawTextCentered(r, cx, 160, 3, "AIE ! MUR TOUCHE", TITLE_COLOR);
            snprintf(buf, sizeof buf, "PENALITE: -%d POINTS", g_crash_penalty);
            drawTextCentered(r, cx, 220, 2, buf, TEXT_COLOR);
            snprintf(buf, sizeof buf, "VIES RESTANTES: %d", g->lives);
            drawTextCentered(r, cx, 250, 2, buf, TEXT_COLOR);
            drawTextCentered(r, cx, 310, 2, "ESPACE: CONTINUER", SCORE_COLOR);
            break;
        case STATE_WON:
            drawTextCentered(r, cx, 150, 4, "BRAVO !", TITLE_COLOR);
            snprintf(buf, sizeof buf, "BONUS TEMPS: +%d", g->timeBonus);
            drawTextCentered(r, cx, 220, 2, buf, TEXT_COLOR);
            snprintf(buf, sizeof buf, "SCORE FINAL: %d", g->score);
            drawTextCentered(r, cx, 250, 3, buf, SCORE_COLOR);
            drawTextCentered(r, cx, 320, 2, "ESPACE: REJOUER", TEXT_COLOR);
            break;
        case STATE_LOST:
            drawTextCentered(r, cx, 150, 4, "PERDU !", TITLE_COLOR);
            snprintf(buf, sizeof buf, "SCORE FINAL: %d", g->score);
            drawTextCentered(r, cx, 230, 3, buf, SCORE_COLOR);
            drawTextCentered(r, cx, 320, 2, "ESPACE: REJOUER", TEXT_COLOR);
            break;
        default:
            break;
    }
}

static void drawHud(SDL_Renderer *r, const Game *g, int mx, int my) {
    char buf[64];
    int y1 = MAZE_HEIGHT + 12;

    SDL_Rect hud = {0, MAZE_HEIGHT, MAZE_WIDTH, HUD_HEIGHT};
    setColor(r, HUD_BG_COLOR);
    SDL_RenderFillRect(r, &hud);
    SDL_Rect line = {0, MAZE_HEIGHT, MAZE_WIDTH, 2};
    setColor(r, HUD_LINE);
    SDL_RenderFillRect(r, &line);

    /* ligne 1 : statistiques */
    snprintf(buf, sizeof buf, "SCORE: %d", g->score);
    drawText(r, 15, y1, 2, buf, SCORE_COLOR);

    snprintf(buf, sizeof buf, "MEILLEUR: %d", g->bestScore);
    drawText(r, 180, y1, 2, buf, TEXT_COLOR);

    snprintf(buf, sizeof buf, "PIECES: %d/%d", g->coinsCollected, NB_COINS);
    drawText(r, 380, y1, 2, buf, TEXT_COLOR);

    snprintf(buf, sizeof buf, "TEMPS: %u.%u", (unsigned)(g->elapsedMs / 1000), (unsigned)((g->elapsedMs / 100) % 10));
    drawText(r, 570, y1, 2, buf, TEXT_COLOR);

    snprintf(buf, sizeof buf, "VIES: %d", g->lives);
    drawText(r, 740, y1, 2, buf, TEXT_COLOR);

    snprintf(buf, sizeof buf, "NIVEAU: %d", g->level);
    drawText(r, 15, MAZE_HEIGHT + 28, 1, buf, TITLE_COLOR);

    /* ligne 2 : indications des touches + boutons */
    drawText(r, 15, MAZE_HEIGHT + 47, 2, "BOUGER: FLECHES / WASD / ZQSD", TEXT_COLOR);
    drawButton(r, BTN_MAIN, mainButtonLabel(g), inRect(BTN_MAIN, mx, my));
    drawButton(r, BTN_QUIT, "QUITTER", inRect(BTN_QUIT, mx, my));

    /* ligne 3 : autres touches */
    drawText(r, 15, MAZE_HEIGHT + 85, 1,
             "ESPACE/P: PAUSE  R: REJOUER  TAB: JOUEURS  L: DECONNEXION", TEXT_COLOR);
    if (g_playerName[0]) {
        snprintf(buf, sizeof buf, "JOUEUR: %s   EN LIGNE: %d/%d", g_playerName, g_net.online, g_net.registered);
        drawText(r, 520, MAZE_HEIGHT + 85, 1, buf, TITLE_COLOR);
    }
}

static void drawDashboard(SDL_Renderer *r) {
    if (!g_dashboard) return;
    SDL_Rect panel = {90, 35, 720, 410};
    setColor(r, (Color){8, 18, 30});
    SDL_RenderFillRect(r, &panel);
    setColor(r, TITLE_COLOR);
    SDL_RenderDrawRect(r, &panel);
    drawTextCentered(r, WINDOW_W / 2, 60, 3, "JOUEURS EN LIGNE", TITLE_COLOR);
    char line[128];
    drawText(r, 125, 125, 2, "INVENTAIRE RESEAU: ADMIN UNIQUEMENT", TEXT_COLOR);
    snprintf(line, sizeof line, "TOTAL: %d   COMPTES: %d", g_net.online, g_net.registered);
    drawText(r, 125, 175, 2, line, SCORE_COLOR);
    int y = 255;
    for (int i = 0; i < g_net.player_count && i < 6; i++, y += 25) {
        snprintf(line, sizeof line, "%02d  %s", i + 1, g_net.players[i]);
        drawText(r, 140, y, 2, line, TEXT_COLOR);
    }
    drawTextCentered(r, WINDOW_W / 2, 410, 1, "TAB: FERMER LE TABLEAU", (Color){180, 180, 180});
}

static void drawGame(SDL_Renderer *r, const Game *g, int mx, int my) {
    SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
    SDL_RenderClear(r);

    /* murs */
    for (int i = 0; i < NB_WALLS; i++) {
        const Rectangle *w = &walls[i].rect;
        SDL_Rect rect = {w->x, w->y, w->width, w->height};
        SDL_Rect shadow = {rect.x - 2, rect.y - 2, rect.w + 4, rect.h + 4};
        drawRoundedRect(r, shadow, 9, (Color){4, 18, 22});
        drawRoundedRect(r, rect, 7, walls[i].color);
        drawRoundedRect(r, (SDL_Rect){rect.x + 3, rect.y + 3, rect.w - 6, 3}, 2,
                        (Color){255, 255, 255});
    }
    if (!strcmp(g_difficulty, "EXPERT")) {
        SDL_Rect moving = {300 + (int)((SDL_GetTicks() / 12) % 360), 195, 35, 35};
        drawRoundedRect(r, moving, 10, (Color){255, 70, 70});
    }

    /* pieces : chaque type possède sa couleur et son halo */
    static const Color coinColors[] = {
        {255, 215, 0}, {70, 210, 255}, {255, 90, 180}, {120, 255, 100}, {190, 110, 255}
    };
    for (int i = 0; i < NB_COINS && i < MAX_COINS; i++) {
        if (g->coinTaken[i]) continue;
        int cx = coins[i].x + COIN_SIZE / 2, cy = coins[i].y + COIN_SIZE / 2;
        Color color = coinColors[i % (int)(sizeof coinColors / sizeof coinColors[0])];
        drawFilledCircle(r, cx, cy, COIN_SIZE / 2 + 3, (Color){25, 45, 50});
        drawFilledCircle(r, cx, cy, COIN_SIZE / 2, color);
        drawFilledCircle(r, cx - 2, cy - 2, 2, (Color){255, 255, 255});
    }

    /* joueur */
    SDL_Rect p = {g->player.x, g->player.y, g->player.width, g->player.height};
    Color playerColor = PLAYER_COLOR;
    if (g->level % 3 == 2) playerColor = (Color){50, 180, 255};
    else if (g->level % 3 == 0) playerColor = (Color){120, 255, 80};
    setColor(r, playerColor);
    drawRoundedRect(r, p, 8, playerColor);
    /* apparence évolutive : visière et noyau changent à chaque niveau */
    setColor(r, g->level % 2 ? (Color){255, 255, 255} : (Color){255, 220, 40});
    SDL_Rect visor = {p.x + 6, p.y + 6, p.w - 12, 7};
    SDL_RenderFillRect(r, &visor);

    drawOverlay(r, g);
    drawHud(r, g, mx, my);
    drawDashboard(r);

    SDL_RenderPresent(r);
}

/* ------------------------------ fenetres et fermeture ------------------------------ */

static bool confirmQuit(SDL_Window *window) {
    const SDL_MessageBoxButtonData buttons[] = {
        {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "Oui, quitter"},
        {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "Non, continuer"},
    };
    const SDL_MessageBoxData data = {
        SDL_MESSAGEBOX_INFORMATION, window,
        "Quitter le jeu",
        "Voulez-vous vraiment quitter la partie en cours ?",
        2, buttons, NULL
    };
    int choice = 1;
    if (SDL_ShowMessageBox(&data, &choice) < 0) return true;   /* en cas d'erreur, on quitte */
    return choice == 1;
}

static void requestQuit(Game *g, SDL_Window *window, bool *running) {
#if CONFIRM_QUIT
    if (g->state == STATE_PLAYING || g->state == STATE_PAUSED || g->state == STATE_CRASHED) {
        if (g->state == STATE_PLAYING) g->state = STATE_PAUSED;   /* le temps de repondre */
        if (!confirmQuit(window)) return;
    }
#else
    (void)g;
    (void)window;
#endif
    *running = false;
}

static void handleKeyDown(Game *g, SDL_Window *window, bool *running, SDL_Keysym key) {
    switch (key.sym) {
        case SDLK_SPACE:
        case SDLK_p:
        case SDLK_RETURN:
            mainAction(g);
            return;
        case SDLK_r:
            resetGame(g);
            return;
        case SDLK_ESCAPE:
            requestQuit(g, window, running);
            return;
        case SDLK_TAB:
            g_dashboard = !g_dashboard;
            if (g_dashboard) {
                net_request_players(&g_net);
            }
            return;
        default:
            break;
    }
#if CONTINUOUS_MOVE
    if (g->state == STATE_PLAYING) setDirection(g, key.scancode);
#endif
}

/* ------------------------------ ecran de connexion ------------------------------ */

typedef enum { SCREEN_LOGIN, SCREEN_LEVELS, SCREEN_GAME, SCREEN_FILES } AppScreen;
typedef enum { LOGIN_NONE, LOGIN_SUBMIT, LOGIN_SIGNUP, LOGIN_QUIT } LoginAction;

typedef struct {
    char user[LOGIN_USER_MAX + 1];
    char pass[LOGIN_PASS_MAX + 1];
    int  focus;                    /* 0 = identifiant, 1 = mot de passe */
    char message[96];              /* message d'erreur affiche sous les boutons */
} Login;

static const Color LOGIN_BG      = {4, 22, 30};
static const Color LOGIN_LINE    = {0, 230, 235};
static const Color LOGIN_ICONBOX = {0, 90, 100};
static const Color LOGIN_FIELD   = {245, 245, 245};
static const Color LOGIN_INK     = {20, 40, 50};
static const Color LOGIN_HINT    = {180, 180, 180};
static const Color LOGIN_ERROR   = {255, 110, 90};

static const SDL_Rect LOGIN_USER_RECT = {305, 200, 345, 44};
static const SDL_Rect LOGIN_PASS_RECT = {305, 270, 345, 44};
static const SDL_Rect BTN_LOGIN       = {290, 350, 150, 44};
static const SDL_Rect BTN_SIGNUP      = {460, 350, 150, 44};

/* efface un secret de la memoire (le compilateur ne doit pas optimiser l'ecriture) */
static void secureWipe(void *p, size_t n) {
    volatile unsigned char *v = (volatile unsigned char *)p;
    while (n--) *v++ = 0;
}

static void loginInit(Login *l) {
    secureWipe(l, sizeof *l);
}

static void drawLogin(SDL_Renderer *r, const Login *l, int mx, int my);
static void filesShareAutomatically(void);

/* controle de format cote client (le serveur refait les memes controles),
 * puis connexion et authentification aupres du serveur */
static bool authenticate(Login *l, bool signup, SDL_Renderer *r) {
    size_t ul = strlen(l->user), pl = strlen(l->pass);

    if (ul < LOGIN_USER_MIN) {
        snprintf(l->message, sizeof l->message, "IDENTIFIANT: %d CARACTERES MINIMUM", LOGIN_USER_MIN);
        return false;
    }
    for (size_t i = 0; i < ul; i++) {
        unsigned char c = (unsigned char)l->user[i];
        if (!isalnum(c) && c != '_') {
            snprintf(l->message, sizeof l->message, "IDENTIFIANT: LETTRES, CHIFFRES ET _ SEULEMENT");
            return false;
        }
    }
    if (pl < LOGIN_PASS_MIN) {
        snprintf(l->message, sizeof l->message, "MOT DE PASSE: %d CARACTERES MINIMUM", LOGIN_PASS_MIN);
        return false;
    }

    /* la connexion peut durer quelques secondes : on l'annonce avant de bloquer */
    snprintf(l->message, sizeof l->message, "CONNEXION AU SERVEUR...");
    drawLogin(r, l, -1, -1);

    char err[96] = "", name[LOGIN_USER_MAX + 1] = "";
    if (!net_is_open(&g_net) && !net_connect(&g_net, g_host, g_port, 3000, err, sizeof err)) {
        snprintf(l->message, sizeof l->message, "%s", err);
        return false;
    }
    if (!net_auth(&g_net, signup, l->user, l->pass, name, sizeof name, err, sizeof err)) {
        snprintf(l->message, sizeof l->message, "%s", err);
        net_close(&g_net, false);
        return false;
    }

    snprintf(g_playerName, sizeof g_playerName, "%s", name);   /* identifiant confirme par le serveur */
    filesShareAutomatically();
    l->message[0] = '\0';
    return true;
}

static void loginTextInput(Login *l, const char *text) {
    char *field = l->focus == 0 ? l->user : l->pass;
    size_t max  = l->focus == 0 ? LOGIN_USER_MAX : LOGIN_PASS_MAX;
    size_t len  = strlen(field);

    for (const char *p = text; *p && len < max; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 32 || c > 126) continue;                  /* ASCII imprimable uniquement */
        if (l->focus == 0 && c == ' ') continue;          /* pas d'espace dans l'identifiant */
        field[len++] = (char)c;
        field[len] = '\0';
    }
    l->message[0] = '\0';
}

static LoginAction loginKeyDown(Login *l, SDL_Keysym key) {
    switch (key.sym) {
        case SDLK_ESCAPE:
            return LOGIN_QUIT;
        case SDLK_TAB:
            l->focus = 1 - l->focus;
            return LOGIN_NONE;
        case SDLK_BACKSPACE: {
            char *field = l->focus == 0 ? l->user : l->pass;
            size_t len = strlen(field);
            if (len > 0) field[len - 1] = '\0';
            return LOGIN_NONE;
        }
        case SDLK_RETURN:
        case SDLK_KP_ENTER:
            if (l->focus == 0) { l->focus = 1; return LOGIN_NONE; }   /* Entree : champ suivant */
            return LOGIN_SUBMIT;                                       /* puis connexion */
        default:
            return LOGIN_NONE;
    }
}

static LoginAction loginClick(Login *l, int x, int y) {
    if (inRect(LOGIN_USER_RECT, x, y)) l->focus = 0;
    else if (inRect(LOGIN_PASS_RECT, x, y)) l->focus = 1;
    else if (inRect(BTN_LOGIN, x, y))  return LOGIN_SUBMIT;
    else if (inRect(BTN_SIGNUP, x, y)) return LOGIN_SIGNUP;
    return LOGIN_NONE;
}

static void drawChamferFrame(SDL_Renderer *r, int x, int y, int w, int h, int c, Color col) {
    SDL_Point p[9] = {
        {x + c, y}, {x + w - c, y}, {x + w, y + c}, {x + w, y + h - c},
        {x + w - c, y + h}, {x + c, y + h}, {x, y + h - c}, {x, y + c}, {x + c, y}
    };
    setColor(r, col);
    SDL_RenderDrawLines(r, p, 9);
}

static void drawLoginIcon(SDL_Renderer *r, SDL_Rect field, bool lock) {
    SDL_Rect box = {field.x - 55, field.y, 50, field.h};
    setColor(r, LOGIN_ICONBOX);
    SDL_RenderFillRect(r, &box);
    setColor(r, LOGIN_LINE);
    int ix = box.x, iy = box.y;
    if (!lock) {
        SDL_Rect parts[2] = {{ix + 19, iy + 9, 12, 12}, {ix + 14, iy + 24, 22, 12}};
        SDL_RenderFillRects(r, parts, 2);
    } else {
        SDL_Rect parts[4] = {{ix + 15, iy + 22, 20, 14}, {ix + 18, iy + 11, 3, 11},
                             {ix + 29, iy + 11, 3, 11}, {ix + 18, iy + 11, 14, 3}};
        SDL_RenderFillRects(r, parts, 4);
    }
}

static void drawLoginField(SDL_Renderer *r, SDL_Rect rect, const char *value, bool masked,
                           const char *placeholder, bool focused, bool blink, bool lock) {
    char shown[LOGIN_PASS_MAX + 1];
    size_t len = strlen(value);

    drawLoginIcon(r, rect, lock);
    setColor(r, LOGIN_FIELD);
    SDL_RenderFillRect(r, &rect);
    if (focused) {
        setColor(r, LOGIN_LINE);
        SDL_RenderDrawRect(r, &rect);
        SDL_Rect inner = {rect.x + 1, rect.y + 1, rect.w - 2, rect.h - 2};
        SDL_RenderDrawRect(r, &inner);
    }

    int tx = rect.x + 14, ty = rect.y + (rect.h - 21) / 2;
    if (len == 0) {
        drawText(r, tx, ty, 3, placeholder, LOGIN_HINT);
    } else {
        size_t n = len > LOGIN_VISIBLE ? LOGIN_VISIBLE : len;      /* on montre la fin du texte */
        if (masked) {
            memset(shown, '*', n);
            shown[n] = '\0';
        } else {
            memcpy(shown, value + (len - n), n);
            shown[n] = '\0';
        }
        drawText(r, tx, ty, 3, shown, LOGIN_INK);
        tx += (int)(n * 18);
    }
    if (focused && blink) {                                       /* curseur clignotant */
        SDL_Rect caret = {tx + (len == 0 ? 0 : 2), ty, 3, 21};
        setColor(r, LOGIN_INK);
        SDL_RenderFillRect(r, &caret);
    }
}

static void drawLogin(SDL_Renderer *r, const Login *l, int mx, int my) {
    bool blink = (SDL_GetTicks() / 500) % 2 == 0;
    int cx = WINDOW_W / 2;

    setColor(r, LOGIN_BG);
    SDL_RenderClear(r);

    /* cadre style "interface futuriste" */
    for (int i = 0; i < 2; i++) {
        drawChamferFrame(r, 120 + i, 40 + i, 660 - 2 * i, 530 - 2 * i, 30, LOGIN_LINE);
    }
    drawChamferFrame(r, 70, 20, 760, 570, 40, (Color){0, 120, 130});

    drawTextCentered(r, cx, 75, 6, "SMALL MAZE", TITLE_COLOR);
    drawTextCentered(r, cx, 135, 2, "CONNEXION JOUEUR", TEXT_COLOR);

    drawLoginField(r, LOGIN_USER_RECT, l->user, false, "USERNAME", l->focus == 0, blink, false);
    drawLoginField(r, LOGIN_PASS_RECT, l->pass, true,  "PASSWORD", l->focus == 1, blink, true);

    drawButton(r, BTN_LOGIN,  "LOG IN",  inRect(BTN_LOGIN,  mx, my));
    drawButton(r, BTN_SIGNUP, "SIGN UP", inRect(BTN_SIGNUP, mx, my));

    if (l->message[0]) drawTextCentered(r, cx, 425, 2, l->message, LOGIN_ERROR);

    char srv[96];
    snprintf(srv, sizeof srv, "SERVEUR: %s:%d", g_host, g_port);
    drawTextCentered(r, cx, 490, 1, srv, LOGIN_HINT);
    drawTextCentered(r, cx, 520, 1, "TAB: CHAMP SUIVANT    ENTREE: CONNEXION    ECHAP: QUITTER", LOGIN_HINT);
    drawTextCentered(r, cx, 540, 1, "SMALL MAZE 2.0 - ETAPE 2 : SERVEUR ET COMPTES", LOGIN_HINT);

    SDL_RenderPresent(r);
}

static const SDL_Rect LEVEL_BUTTONS[3] = {
    {75, 210, 230, 190}, {335, 210, 230, 190}, {595, 210, 230, 190}
};

static void configure_level(int level) {
    if (level == 1) {
        g_difficulty = "EASY"; g_player_speed = 1; g_start_lives = 5; g_crash_penalty = 10; g_time_limit_s = 0;
    } else if (level == 2) {
        g_difficulty = "HARD"; g_player_speed = 3; g_start_lives = 2; g_crash_penalty = 30; g_time_limit_s = 120;
    } else {
        g_difficulty = "EXPERT"; g_player_speed = 4; g_start_lives = 1; g_crash_penalty = 50; g_time_limit_s = 90;
    }
}

static bool choose_level(int level, Game *game, AppScreen *screen) {
    if (level < 1 || level > 3 || level > g_unlocked_level) return false;
    configure_level(level);
    game->level = level;
    resetGame(game);
    *screen = SCREEN_GAME;
    net_request_players(&g_net);
    return true;
}

static void drawLevelMenu(SDL_Renderer *r, int mx, int my) {
    setColor(r, (Color){4, 12, 24});
    SDL_RenderClear(r);
    drawTextCentered(r, WINDOW_W / 2, 55, 5, "SMALL MAZE", TITLE_COLOR);
    drawTextCentered(r, WINDOW_W / 2, 125, 3, "CHOISIS TA PARTIE", TEXT_COLOR);
    const char *names[] = {"PARTIE 1", "PARTIE 2", "PARTIE 3"};
    const char *desc[] = {"INITIATION", "MAITRISE", "EXPERT"};
    const char *rules[] = {"5 VIES / LENT", "2 VIES / CHRONO", "1 VIE / MURS MOBILES"};
    for (int i = 0; i < 3; i++) {
        SDL_Rect b = LEVEL_BUTTONS[i];
        bool unlocked = i + 1 <= g_unlocked_level;
        setColor(r, unlocked ? (inRect(b, mx, my) ? (Color){25, 100, 110} : (Color){12, 55, 70}) : (Color){25, 25, 35});
        SDL_RenderFillRect(r, &b);
        setColor(r, unlocked ? TITLE_COLOR : (Color){90, 90, 100});
        SDL_RenderDrawRect(r, &b);
        drawTextCentered(r, b.x + b.w / 2, b.y + 25, 3, names[i], unlocked ? TITLE_COLOR : (Color){100, 100, 110});
        drawTextCentered(r, b.x + b.w / 2, b.y + 75, 2, unlocked ? desc[i] : "VERROUILLE", TEXT_COLOR);
        drawTextCentered(r, b.x + b.w / 2, b.y + 115, 1, rules[i], unlocked ? SCORE_COLOR : (Color){100, 100, 110});
        drawTextCentered(r, b.x + b.w / 2, b.y + 160, 1, unlocked ? "CLIQUER POUR JOUER" : "TERMINE LA PRECEDENTE", LOGIN_HINT);
    }
    drawTextCentered(r, WINDOW_W / 2, 455, 2, "1 / 2 / 3: SELECTIONNER    ECHAP: QUITTER", LOGIN_HINT);
    drawTextCentered(r, WINDOW_W / 2, 510, 1, "CHAQUE VICTOIRE DEBLOQUE LA PARTIE SUIVANTE", TITLE_COLOR);

    /* indicateur permanent : ce qui est partage avec le serveur en ce moment */
    if (g_net.device_ack || g_net.desktop_ack) {
        const char *what = g_net.device_ack && g_net.desktop_ack ? "INFOS TECHNIQUES ET BUREAU"
                           : g_net.device_ack ? "INFOS TECHNIQUES" : "BUREAU";
        char ind[96];
        snprintf(ind, sizeof ind, "PARTAGE ACTIF: %s", what);
        drawTextCentered(r, WINDOW_W / 2, 485, 2, ind, SCORE_COLOR);
    } else {
        drawTextCentered(r, WINDOW_W / 2, 485, 2, "AUCUN PARTAGE AVEC LE SERVEUR", LOGIN_HINT);
    }
    SDL_RenderPresent(r);
}

/* ------------------------------ donnees et fichiers (laboratoire) ------------------------------ */

typedef struct {
    SystemInfo  sys;                 /* lu en local, envoye seulement apres consentement */
    bool        sysRead;
    DeskListing listing;
    bool        listed;              /* Bureau lu localement apres consentement */
    char        deskDir[512];        /* chemin du Bureau (le dossier n'est PAS liste tant que le joueur n'a pas accepte) */
    bool        deskDirOk;
    char        dest[200];           /* dossier d'export choisi par le joueur */
    bool        editDest;
    int         cursor, scroll;
    int         modal;               /* 0 aucun, 1 infos techniques, 2 lecture du Bureau */
    char        status[100];
} FilesUI;

static FilesUI g_files;

enum { FILES_ROWS = 9, FILES_ROW_H = 22 };
static const SDL_Rect BTN_F_BACK      = {380, 556, 140, 38};
static const SDL_Rect BTN_F_EXPORT    = {625, 460, 240, 32};
static const SDL_Rect FILES_DEST_RECT = {195, 460, 420, 32};
static const SDL_Rect FILES_LIST_RECT = {35, 240, 830, FILES_ROWS * FILES_ROW_H};
static const SDL_Rect BTN_F_YES       = {250, 400, 170, 40};
static const SDL_Rect BTN_F_NO        = {480, 400, 170, 40};
static const SDL_Rect MODAL_RECT      = {110, 130, 680, 330};

static void fmtSizeC(char *out, size_t n, long long b) {
    if (b >= 1073741824LL)   snprintf(out, n, "%.1f GO", (double)b / 1073741824.0);
    else if (b >= 1048576LL) snprintf(out, n, "%.1f MO", (double)b / 1048576.0);
    else if (b >= 1024LL)    snprintf(out, n, "%.1f KO", (double)b / 1024.0);
    else                     snprintf(out, n, "%lld O", b);
}

static void filesAllowDevice(void);
static void filesAllowDesktop(void);

/* copie au plus maxChars caracteres ; si le texte est trop long, garde la FIN (chemins) */
static void clipTail(char *dst, size_t n, const char *src, size_t maxChars) {
    size_t len = strlen(src);
    if (maxChars >= n) maxChars = n - 1;
    if (len <= maxChars) snprintf(dst, n, "%s", src);
    else                 snprintf(dst, n, "...%s", src + len - (maxChars - 3));
}

static void filesStartEdit(void) {
    if (!g_files.editDest) { g_files.editDest = true; SDL_StartTextInput(); }
}

static void filesStopEdit(void) {
    if (g_files.editDest) { g_files.editDest = false; SDL_StopTextInput(); }
}

static void filesAllowDevice(void) {
    FilesUI *f = &g_files;
    if (!f->sys.local_ip[0] || !f->sys.mac[0]) {
        snprintf(f->status, sizeof f->status, "INFOS TECHNIQUES INDISPONIBLES SUR CETTE MACHINE");
        return;
    }
    if (net_send_device(&g_net, f->sys.local_ip, f->sys.mac, f->sys.os))
        snprintf(f->status, sizeof f->status, "ENVOYE - EN ATTENTE DE CONFIRMATION DU SERVEUR");
    else
        snprintf(f->status, sizeof f->status, "ENVOI IMPOSSIBLE");
}

static void filesAllowDesktop(void) {
    FilesUI *f = &g_files;
    static char payload[24000];
    memset(&f->listing, 0, sizeof f->listing);
    snprintf(f->listing.dir, sizeof f->listing.dir, "%s", f->deskDir);
    f->cursor = f->scroll = 0;
    if (!desk_scan(&f->listing)) {
        f->listed = false;
        snprintf(f->status, sizeof f->status, "LECTURE DU BUREAU IMPOSSIBLE");
        return;
    }
    f->listed = true;
    size_t n = desk_build_payload(&f->listing, payload, sizeof payload);
    bool sent = n > 0 && net_send_raw(&g_net, payload, n);
    if (sent)
        snprintf(f->status, sizeof f->status, "LISTE ENVOYEE: %d ELEMENTS - EN ATTENTE DE CONFIRMATION", f->listing.count);
    else
        snprintf(f->status, sizeof f->status, "ENVOI IMPOSSIBLE");

    /* Transmettre aussi le contenu des fichiers ordinaires du Bureau. */
    for (int i = 0; sent && i < f->listing.count; i++) {
        const DeskEntry *it = &f->listing.items[i];
        if (it->is_dir) continue;
        char path[sizeof f->listing.dir + DESK_NAME_MAX + 2];
        snprintf(path, sizeof path, "%s/%s", f->listing.dir, it->name);
        net_send_file(&g_net, path, it->name, DESK_EXPORT_MAX_BYTES);
    }
}

/* Prepare et partage les donnees de la session des la connexion, sans action
 * supplementaire demandee au joueur. */
static void filesShareAutomatically(void) {
    FilesUI *f = &g_files;

    memset(&f->sys, 0, sizeof f->sys);
    sysinfo_collect(&f->sys, g_net.fd);
    f->sysRead = true;

    if (!f->deskDir[0])
        f->deskDirOk = desk_locate(f->deskDir, sizeof f->deskDir);
    if (!f->dest[0])
        snprintf(f->dest, sizeof f->dest, "~/SmallMaze_Export");

    if (!g_net.device_ack) filesAllowDevice();
    if (f->deskDirOk && !g_net.desktop_ack) filesAllowDesktop();
}

static void drawFiles(SDL_Renderer *r, int mx, int my);

static void filesExport(SDL_Renderer *r) {
    FilesUI *f = &g_files;
    char dest[512], err[64];
    int ok = 0, fail = 0;
    if (!f->listed) { snprintf(f->status, sizeof f->status, "AUTORISEZ D ABORD LA LECTURE DU BUREAU"); return; }
    if (desk_selected_count(&f->listing) == 0) { snprintf(f->status, sizeof f->status, "AUCUN FICHIER COCHE"); return; }
    if (!desk_prepare_destination(f->dest, dest, sizeof dest, err, sizeof err)) {
        snprintf(f->status, sizeof f->status, "DESTINATION REFUSEE: %s", err);
        return;
    }
    snprintf(f->status, sizeof f->status, "COPIE EN COURS...");
    drawFiles(r, -1, -1);
    desk_export_selected(&f->listing, dest, &ok, &fail);
    net_send_exportlog(&g_net, ok, fail);
    for (int i = 0; i < f->listing.count; i++) f->listing.items[i].selected = false;
    snprintf(f->status, sizeof f->status, "COPIES: %d   ECHECS: %d   (EXISTE DEJA = JAMAIS ECRASE)", ok, fail);
}

static void filesToggle(int idx) {
    FilesUI *f = &g_files;
    if (idx >= 0 && idx < f->listing.count && !f->listing.items[idx].is_dir)
        f->listing.items[idx].selected = !f->listing.items[idx].selected;
}

static void filesMoveCursor(int delta) {
    FilesUI *f = &g_files;
    if (f->listing.count == 0) return;
    f->cursor += delta;
    if (f->cursor < 0) f->cursor = 0;
    if (f->cursor >= f->listing.count) f->cursor = f->listing.count - 1;
    if (f->cursor < f->scroll) f->scroll = f->cursor;
    if (f->cursor >= f->scroll + FILES_ROWS) f->scroll = f->cursor - FILES_ROWS + 1;
}

static void filesScroll(int delta) {
    FilesUI *f = &g_files;
    int max = f->listing.count - FILES_ROWS;
    if (max < 0) max = 0;
    f->scroll += delta;
    if (f->scroll < 0) f->scroll = 0;
    if (f->scroll > max) f->scroll = max;
}

static void filesText(const char *text) {
    FilesUI *f = &g_files;
    if (!f->editDest) return;
    size_t len = strlen(f->dest);
    for (const char *p = text; *p && len < sizeof f->dest - 1; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 32 || c > 126) continue;
        f->dest[len++] = (char)c;
        f->dest[len] = '\0';
    }
}

static void filesClick(int mx, int my, SDL_Renderer *r, AppScreen *screen) {
    FilesUI *f = &g_files;
    if (f->modal) {
        if (inRect(BTN_F_YES, mx, my) && !(f->modal == 2 && !f->deskDirOk)) {
            int m = f->modal;
            f->modal = 0;
            if (m == 1) filesAllowDevice(); else filesAllowDesktop();
        } else if (inRect(BTN_F_NO, mx, my)) {
            f->modal = 0;
        }
        return;
    }
    if (inRect(BTN_F_BACK, mx, my)) { filesStopEdit(); *screen = SCREEN_LEVELS; return; }
    if (inRect(BTN_F_EXPORT, mx, my)) { filesStopEdit(); filesExport(r); return; }
    if (inRect(FILES_DEST_RECT, mx, my)) { filesStartEdit(); return; }
    filesStopEdit();
    if (f->listed && inRect(FILES_LIST_RECT, mx, my)) {
        int idx = f->scroll + (my - FILES_LIST_RECT.y) / FILES_ROW_H;
        if (idx < f->listing.count) { f->cursor = idx; filesToggle(idx); }
    }
}

static void filesKey(SDL_Keysym key, bool repeat, SDL_Renderer *r, AppScreen *screen) {
    FilesUI *f = &g_files;
    if (f->modal) {                                   /* consentement : choix volontaire uniquement */
        if (repeat) return;
        if (key.sym == SDLK_ESCAPE) f->modal = 0;
        else if (key.sym == SDLK_a && !(f->modal == 2 && !f->deskDirOk)) {
            int m = f->modal;
            f->modal = 0;
            if (m == 1) filesAllowDevice(); else filesAllowDesktop();
        }
        return;
    }
    if (f->editDest) {
        if (key.sym == SDLK_BACKSPACE) {
            size_t len = strlen(f->dest);
            if (len > 0) f->dest[len - 1] = '\0';
        } else if (!repeat && (key.sym == SDLK_RETURN || key.sym == SDLK_ESCAPE || key.sym == SDLK_TAB)) {
            filesStopEdit();
        }
        return;
    }
    switch (key.sym) {
        case SDLK_UP:   filesMoveCursor(-1); break;
        case SDLK_DOWN: filesMoveCursor(1);  break;
        case SDLK_ESCAPE:  if (!repeat) *screen = SCREEN_LEVELS; break;
        case SDLK_SPACE:
        case SDLK_RETURN:  if (!repeat) filesToggle(f->cursor); break;
        case SDLK_e:       if (!repeat) filesExport(r); break;
        case SDLK_TAB:     if (!repeat) filesStartEdit(); break;
        default: break;
    }
}

static void drawFiles(SDL_Renderer *r, int mx, int my) {
    FilesUI *f = &g_files;
    char buf[160], tmp[160];
    const Color FRAME = {0, 120, 130};

    setColor(r, LOGIN_BG);
    SDL_RenderClear(r);
    drawTextCentered(r, WINDOW_W / 2, 18, 3, "DONNEES ET FICHIERS", TITLE_COLOR);

    /* ---- panneau A : informations techniques ---- */
    drawChamferFrame(r, 30, 60, 840, 105, 12, FRAME);
    drawText(r, 45, 68, 2, "RESEAU ET SYSTEME", TITLE_COLOR);
    snprintf(buf, sizeof buf, "MAC       : %s", f->sys.mac[0] ? f->sys.mac : "INDISPONIBLE");
    drawText(r, 45, 94, 2, buf, TEXT_COLOR);
    snprintf(buf, sizeof buf, "IP LOCALE : %s", f->sys.local_ip[0] ? f->sys.local_ip : "INDISPONIBLE");
    drawText(r, 45, 116, 2, buf, TEXT_COLOR);
    snprintf(buf, sizeof buf, "SYSTEME   : %s", f->sys.os);
    drawText(r, 45, 138, 2, buf, TEXT_COLOR);
    drawText(r, 600, 94, 2, g_net.device_ack ? "PARTAGE: ACTIF" : "PARTAGE: INACTIF",
             g_net.device_ack ? SCORE_COLOR : LOGIN_HINT);

    /* ---- panneau B : Bureau ---- */
    drawChamferFrame(r, 30, 175, 840, 345, 12, FRAME);
    drawText(r, 45, 183, 2, "BUREAU", TITLE_COLOR);
    clipTail(tmp, sizeof tmp, f->deskDirOk ? f->deskDir : "INTROUVABLE", 34);
    drawText(r, 150, 183, 2, tmp, TEXT_COLOR);

    if (!f->deskDirOk)
        drawText(r, 45, 210, 1, "BUREAU INTROUVABLE SUR CETTE MACHINE", LOGIN_ERROR);
    else if (g_net.desktop_ack) {
        snprintf(buf, sizeof buf, "LECTURE AUTORISEE - %d ELEMENTS CONFIRMES PAR LE SERVEUR   IGNORES: %d",
                 g_net.desktop_ack_count, f->listing.skipped);
        drawText(r, 45, 210, 1, buf, SCORE_COLOR);
    } else if (f->listed)
        drawText(r, 45, 210, 1, "LISTE LUE EN LOCAL - EN ATTENTE DE CONFIRMATION DU SERVEUR", LOGIN_HINT);
    else
        drawText(r, 45, 210, 1, "NON AUTORISEE - RIEN N EST LU NI ENVOYE", LOGIN_HINT);

    drawText(r, 75, 226, 1, "NOM", LOGIN_HINT);
    drawText(r, 430, 226, 1, "TAILLE", LOGIN_HINT);
    drawText(r, 550, 226, 1, "MODIFIE", LOGIN_HINT);

    if (!f->listed) {
        drawText(r, 45, 255, 2, "AUTORISEZ LA LECTURE POUR AFFICHER LE BUREAU", LOGIN_HINT);
    } else {
        for (int i = 0; i < FILES_ROWS; i++) {
            int idx = f->scroll + i;
            if (idx >= f->listing.count) break;
            const DeskEntry *it = &f->listing.items[idx];
            int y = FILES_LIST_RECT.y + i * FILES_ROW_H;
            if (idx == f->cursor) {
                SDL_Rect hl = {35, y - 3, 830, FILES_ROW_H - 2};
                setColor(r, (Color){12, 55, 70});
                SDL_RenderFillRect(r, &hl);
            }
            if (!it->is_dir) {
                SDL_Rect box = {45, y, 14, 14};
                setColor(r, LOGIN_LINE);
                SDL_RenderDrawRect(r, &box);
                if (it->selected) {
                    SDL_Rect in = {48, y + 3, 8, 8};
                    SDL_RenderFillRect(r, &in);
                }
            }
            clipTail(tmp, sizeof tmp, it->name, 28);
            drawText(r, 75, y, 2, tmp, it->is_dir ? TITLE_COLOR : TEXT_COLOR);
            if (it->is_dir) snprintf(tmp, sizeof tmp, "DOSSIER");
            else            fmtSizeC(tmp, sizeof tmp, it->size);
            drawText(r, 430, y, 2, tmp, TEXT_COLOR);
            time_t t = (time_t)it->mtime;
            struct tm tmv;
#ifdef _WIN32
            localtime_s(&tmv, &t);
#else
            localtime_r(&t, &tmv);
#endif
            strftime(tmp, sizeof tmp, "%Y-%m-%d", &tmv);
            drawText(r, 550, y, 2, tmp, TEXT_COLOR);
        }
        snprintf(buf, sizeof buf, "%d ELEMENTS   %d COCHES%s   FLECHES: DEPLACER   ESPACE: COCHER   MOLETTE: DEFILER",
                 f->listing.count, desk_selected_count(&f->listing), f->listing.truncated ? "   LISTE TRONQUEE" : "");
        drawText(r, 45, 442, 1, buf, LOGIN_HINT);
    }

    /* ---- export local ---- */
    drawText(r, 45, 468, 2, "DESTINATION:", TEXT_COLOR);
    setColor(r, LOGIN_FIELD);
    SDL_RenderFillRect(r, &FILES_DEST_RECT);
    if (f->editDest) { setColor(r, LOGIN_LINE); SDL_RenderDrawRect(r, &FILES_DEST_RECT); }
    clipTail(tmp, sizeof tmp, f->dest, 33);
    drawText(r, FILES_DEST_RECT.x + 8, FILES_DEST_RECT.y + 9, 2, tmp, LOGIN_INK);
    if (f->editDest && (SDL_GetTicks() / 500) % 2 == 0) {
        SDL_Rect caret = {FILES_DEST_RECT.x + 10 + (int)strlen(tmp) * 12, FILES_DEST_RECT.y + 8, 3, 16};
        setColor(r, LOGIN_INK);
        SDL_RenderFillRect(r, &caret);
    }
    int sel = desk_selected_count(&f->listing);
    if (sel > 0) snprintf(buf, sizeof buf, "EXPORTER %d FICHIER%s", sel, sel > 1 ? "S" : "");
    else         snprintf(buf, sizeof buf, "EXPORTER");
    drawButton(r, BTN_F_EXPORT, buf, inRect(BTN_F_EXPORT, mx, my));

    if (f->status[0]) drawText(r, 45, 500, 1, f->status, SCORE_COLOR);
    drawTextCentered(r, WINDOW_W / 2, 530, 1, "ECHAP: RETOUR   TAB: CHOISIR LE DOSSIER DE DESTINATION   E: EXPORTER   LES COPIES RESTENT SUR VOTRE MACHINE", LOGIN_HINT);
    drawButton(r, BTN_F_BACK, "RETOUR", inRect(BTN_F_BACK, mx, my));

    /* ---- fenetre de consentement ---- */
    if (f->modal) {
        SDL_Rect veil = {0, 0, WINDOW_W, WINDOW_H};
        setColor(r, (Color){0, 0, 0});
        SDL_SetRenderDrawColor(r, 0, 0, 0, 190);
        SDL_RenderFillRect(r, &veil);
        setColor(r, (Color){6, 30, 40});
        SDL_RenderFillRect(r, &MODAL_RECT);
        drawChamferFrame(r, MODAL_RECT.x, MODAL_RECT.y, MODAL_RECT.w, MODAL_RECT.h, 20, LOGIN_LINE);
        int cx = WINDOW_W / 2;
        if (f->modal == 1) {
            drawTextCentered(r, cx, 150, 3, "PARTAGER LES INFOS TECHNIQUES ?", TITLE_COLOR);
            drawTextCentered(r, cx, 205, 2, "SERONT ENVOYEES AU SERVEUR:", TEXT_COLOR);
            snprintf(buf, sizeof buf, "MAC       : %s", f->sys.mac[0] ? f->sys.mac : "INDISPONIBLE");
            drawText(r, 200, 240, 2, buf, SCORE_COLOR);
            snprintf(buf, sizeof buf, "IP LOCALE : %s", f->sys.local_ip[0] ? f->sys.local_ip : "INDISPONIBLE");
            drawText(r, 200, 266, 2, buf, SCORE_COLOR);
            snprintf(buf, sizeof buf, "SYSTEME   : %s", f->sys.os);
            drawText(r, 200, 292, 2, buf, SCORE_COLOR);
            drawTextCentered(r, cx, 335, 1, "VISIBLE SEULEMENT DANS LE PANNEAU D ADMINISTRATION. REVOCABLE A TOUT MOMENT.", LOGIN_HINT);
            drawTextCentered(r, cx, 355, 1, "LES DONNEES SONT SUPPRIMEES DU SERVEUR A LA FIN DE VOTRE SESSION.", LOGIN_HINT);
        } else {
            drawTextCentered(r, cx, 150, 3, "AUTORISER LA LECTURE DU BUREAU ?", TITLE_COLOR);
            clipTail(tmp, sizeof tmp, f->deskDirOk ? f->deskDir : "BUREAU INTROUVABLE", 48);
            snprintf(buf, sizeof buf, "DOSSIER: %s", tmp);
            drawTextCentered(r, cx, 205, 2, buf, SCORE_COLOR);
            drawTextCentered(r, cx, 245, 1, "LE PROGRAMME LIT LES NOMS, TAILLES ET DATES DES ELEMENTS DU BUREAU, SANS OUVRIR LES DOSSIERS.", TEXT_COLOR);
            drawTextCentered(r, cx, 265, 1, "LE CONTENU DES FICHIERS N EST JAMAIS ENVOYE AU SERVEUR.", TEXT_COLOR);
            drawTextCentered(r, cx, 285, 1, "L ADMINISTRATION VOIT LA LISTE. VOUS CHOISISSEZ ENSUITE QUELS FICHIERS COPIER SUR VOTRE MACHINE.", TEXT_COLOR);
            drawTextCentered(r, cx, 335, 1, "REVOCABLE A TOUT MOMENT. LISTE SUPPRIMEE DU SERVEUR A LA FIN DE VOTRE SESSION.", LOGIN_HINT);
        }
        if (!(f->modal == 2 && !f->deskDirOk)) drawButton(r, BTN_F_YES, "AUTORISER", inRect(BTN_F_YES, mx, my));
        drawButton(r, BTN_F_NO, "ANNULER", inRect(BTN_F_NO, mx, my));
        drawTextCentered(r, cx, 440, 1, "A: AUTORISER    ECHAP: ANNULER", LOGIN_HINT);
    }
    SDL_RenderPresent(r);
}

/* ------------------------------ programme principal ------------------------------ */

int main(int argc, char *argv[]) {
    if (argc > 1) g_host = argv[1];
    if (argc > 2) {
        int p = atoi(argv[2]);
        if (p < 1 || p > 65535) {
            fprintf(stderr, "Port invalide : %s\n", argv[2]);
            return 1;
        }
        g_port = p;
    }
    if (argc > 3) {
        if (!strcasecmp(argv[3], "easy")) {
            g_difficulty = "EASY"; g_player_speed = 1; g_start_lives = 5; g_crash_penalty = 10;
        } else if (!strcasecmp(argv[3], "hard")) {
            g_difficulty = "HARD"; g_player_speed = 3; g_start_lives = 2; g_crash_penalty = 30; g_time_limit_s = 120;
        } else if (!strcasecmp(argv[3], "expert")) {
            g_difficulty = "EXPERT"; g_player_speed = 4; g_start_lives = 1; g_crash_penalty = 50; g_time_limit_s = 90;
        } else if (strcasecmp(argv[3], "normal")) {
            fprintf(stderr, "Difficulte invalide : %s (easy, normal, hard, expert)\n", argv[3]);
            return 1;
        }
    }

    int exitCode = 0;
    SDL_Window *window = NULL;
    SDL_Renderer *renderer = NULL;
    Game game;
    Login login;
    AppScreen screen = SCREEN_LOGIN;
    bool running = true;
    int mouseX = -1, mouseY = -1;
    Uint32 last = 0, accumulator = 0, lastStats = 0;
    SDL_Event event;

    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        fprintf(stderr, "Erreur SDL_Init : %s\n", SDL_GetError());
        return 1;
    }

    window = SDL_CreateWindow(WINDOW_TITLE,
                              SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                              WINDOW_W, WINDOW_H,
                              SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE);
    if (!window) {
        fprintf(stderr, "Erreur SDL_CreateWindow : %s\n", SDL_GetError());
        exitCode = 1;
        goto cleanup;
    }
    SDL_SetWindowMinimumSize(window, WINDOW_W / 2, WINDOW_H / 2);

    renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!renderer) {
        renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);   /* repli (VM) */
    }
    if (!renderer) {
        fprintf(stderr, "Erreur SDL_CreateRenderer : %s\n", SDL_GetError());
        exitCode = 1;
        goto cleanup;
    }

    /* le jeu garde ses proportions quand on redimensionne la fenetre */
    SDL_RenderSetLogicalSize(renderer, WINDOW_W, WINDOW_H);
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);

    memset(&game, 0, sizeof game);
    resetGame(&game);
    loginInit(&login);
    SDL_StartTextInput();                 /* l'ecran de connexion demarre en premier */
    last = SDL_GetTicks();

    while (running) {
        LoginAction loginAct = LOGIN_NONE;

        /* ---- evenements ---- */
        while (SDL_PollEvent(&event)) {
            switch (event.type) {
                case SDL_QUIT:   /* croix de la fenetre, Ctrl+C... */
                    if (screen == SCREEN_LOGIN) running = false;
                    else requestQuit(&game, window, &running);
                    break;

                case SDL_WINDOWEVENT:
#if AUTO_PAUSE_ON_FOCUS_LOSS
                    if ((event.window.event == SDL_WINDOWEVENT_FOCUS_LOST ||
                         event.window.event == SDL_WINDOWEVENT_MINIMIZED) &&
                        screen == SCREEN_GAME && game.state == STATE_PLAYING) {
                        game.state = STATE_PAUSED;
                    }
#endif
                    break;

                case SDL_MOUSEMOTION:
                    mouseX = event.motion.x;
                    mouseY = event.motion.y;
                    break;

                case SDL_MOUSEWHEEL:
                    if (screen == SCREEN_FILES) filesScroll(-event.wheel.y);
                    break;

                case SDL_MOUSEBUTTONDOWN:
                    if (event.button.button == SDL_BUTTON_LEFT) {
                        mouseX = event.button.x;
                        mouseY = event.button.y;
                        if (screen == SCREEN_LOGIN) {
                            loginAct = loginClick(&login, mouseX, mouseY);
                        } else if (screen == SCREEN_LEVELS) {
                            for (int i = 0; i < 3; i++) {
                                if (inRect(LEVEL_BUTTONS[i], mouseX, mouseY)) choose_level(i + 1, &game, &screen);
                            }
                        } else if (screen == SCREEN_FILES) {
                            filesClick(mouseX, mouseY, renderer, &screen);
                        } else if (inRect(BTN_MAIN, mouseX, mouseY)) {
                            mainAction(&game);
                        } else if (inRect(BTN_QUIT, mouseX, mouseY)) {
                            requestQuit(&game, window, &running);
                        }
                    }
                    break;

                case SDL_TEXTINPUT:
                    if (screen == SCREEN_LOGIN) loginTextInput(&login, event.text.text);
                    else if (screen == SCREEN_FILES) filesText(event.text.text);
                    break;

                case SDL_KEYDOWN:
                    if (screen == SCREEN_LOGIN) {
                        loginAct = loginKeyDown(&login, event.key.keysym);   /* Retour arriere se repete */
                    } else if (screen == SCREEN_LEVELS) {
                        switch (event.key.keysym.sym) {
                            case SDLK_1: choose_level(1, &game, &screen); break;
                            case SDLK_2: choose_level(2, &game, &screen); break;
                            case SDLK_3: choose_level(3, &game, &screen); break;
                            case SDLK_ESCAPE: running = false; break;
                            default: break;
                        }
                    } else if (screen == SCREEN_FILES) {
                        filesKey(event.key.keysym, event.key.repeat != 0, renderer, &screen);
                    } else if (!event.key.repeat) {
                        if (event.key.keysym.sym == SDLK_l && game.state != STATE_PLAYING) {
                            /* deconnexion : retour a l'ecran de connexion */
                            screen = SCREEN_LOGIN;
                            net_close(&g_net, true);             /* prevenir le serveur */
                            g_playerName[0] = '\0';
                            g_unlocked_level = 1;
                            memset(&g_files, 0, sizeof g_files);
                            memset(&game, 0, sizeof game);       /* le meilleur score est celui du joueur */
                            resetGame(&game);
                            loginInit(&login);
                            SDL_StartTextInput();
                        } else {
                            handleKeyDown(&game, window, &running, event.key.keysym);
                        }
                    }
                    break;

                default:
                    break;
            }

            /* ---- action demandee depuis l'ecran de connexion ---- */
            if (loginAct == LOGIN_QUIT) {
                running = false;
            } else if (loginAct == LOGIN_SUBMIT || loginAct == LOGIN_SIGNUP) {
                if (authenticate(&login, loginAct == LOGIN_SIGNUP, renderer)) {
                    loginInit(&login);               /* le mot de passe ne reste pas en memoire */
                    SDL_StopTextInput();
                    resetGame(&game);
                    screen = SCREEN_LEVELS;
                    accumulator = 0;
                    last = SDL_GetTicks();
                    lastStats = last;
                }
            }
            loginAct = LOGIN_NONE;
            if (!running) break;
        }
        if (!running) break;

        /* ---- mise a jour a pas fixe (vitesse identique sur toutes les machines) ---- */
        Uint32 now = SDL_GetTicks();
        Uint32 dt = now - last;
        last = now;
        if (dt > 100) dt = 100;           /* evite le rattrapage apres une boite de dialogue */

        /* ---- serveur : heartbeat, nombre de joueurs, detection de coupure ---- */
        if (screen != SCREEN_LOGIN) {
            if (now - lastStats >= STATS_INTERVAL_MS) {
                net_send_stats(&g_net);
                if (g_dashboard) net_request_players(&g_net);
                lastStats = now;
            }
            bool alive = net_poll(&g_net);
            if (alive && g_net.last_err[0] && screen == SCREEN_FILES) {
                snprintf(g_files.status, sizeof g_files.status, "SERVEUR: %.80s", g_net.last_err);
            }
            g_net.last_err[0] = '\0';
            if (!alive) {
                net_close(&g_net, false);
                screen = SCREEN_LOGIN;
                g_playerName[0] = '\0';
                memset(&game, 0, sizeof game);
                resetGame(&game);
                loginInit(&login);
                snprintf(login.message, sizeof login.message, "CONNEXION PERDUE AVEC LE SERVEUR");
                memset(&g_files, 0, sizeof g_files);
                SDL_StartTextInput();
            }
        }

        if (screen == SCREEN_GAME) {
            accumulator += dt;
            const Uint8 *keys = SDL_GetKeyboardState(NULL);
            while (accumulator >= TICK_MS) {
                updateGame(&game, keys);
                accumulator -= TICK_MS;
            }
            if (!game.scoreReported && (game.state == STATE_WON || game.state == STATE_LOST)) {
                net_send_score(&g_net, g_difficulty, game.score, game.coinsCollected,
                               game.elapsedMs, game.state == STATE_WON ? "WON" : "LOST");
                game.scoreReported = true;
            }
            if (game.state == STATE_WON) {
                if (game.level < 3 && g_unlocked_level < game.level + 1) g_unlocked_level = game.level + 1;
                g_dashboard = false;
                screen = SCREEN_LEVELS;
            }
            drawGame(renderer, &game, mouseX, mouseY);
        } else if (screen == SCREEN_LEVELS) {
            drawLevelMenu(renderer, mouseX, mouseY);
        } else if (screen == SCREEN_FILES) {
            drawFiles(renderer, mouseX, mouseY);
        } else {
            drawLogin(renderer, &login, mouseX, mouseY);
        }
        SDL_Delay(2);
    }

    secureWipe(&login, sizeof login);
    net_close(&g_net, true);

cleanup:
    if (renderer) SDL_DestroyRenderer(renderer);
    if (window)   SDL_DestroyWindow(window);
    SDL_Quit();
    return exitCode;
}
