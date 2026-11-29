/* Integrated POSIX/Linux LAN edition.
 * Host owns the complete original game state and combat logic.
 * Client receives printed game output and supplies requested choices.
 * No threads: every prompt/response is synchronous.
 */
#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <termios.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* ANSI SGR colors: supported by most Linux/macOS terminals and Windows Terminal. */
#define CLR_RESET   "\033[0m"
#define CLR_BOLD    "\033[1m"
#define CLR_RED     "\033[31m"
#define CLR_GREEN   "\033[32m"
#define CLR_YELLOW  "\033[33m"
#define CLR_BLUE    "\033[34m"
#define CLR_MAGENTA "\033[35m"
#define CLR_CYAN    "\033[36m"
#define CLR_DIM     "\033[2m"

static int create_server(unsigned short port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0 || listen(fd, 1) < 0) {
        close(fd); return -1;
    }
    printf(CLR_CYAN "Host listening on port %u..." CLR_RESET "\n", port);
    int peer = accept(fd, NULL, NULL);
    close(fd);
    return peer;
}

static int join_server(const char *ip, unsigned short port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1 ||
        connect(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        close(fd); return -1;
    }
    return fd;
}



/* Framed TCP messages: 1-byte kind, 4-byte network-order payload length, payload. */
static int peer_fd = -1;
static int active_player = 0;
static void connection_lost(void) {
    fputs("Connection closed or local input ended.\n", stderr);
    if (peer_fd >= 0) close(peer_fd);
    exit(1);
}
static int send_bytes(int fd, const void *data, size_t size) {
    const unsigned char *p = data;
    while (size) {
        ssize_t n = send(fd, p, size, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n; size -= (size_t)n;
    }
    return 0;
}
static int recv_bytes(int fd, void *data, size_t size) {
    unsigned char *p = data;
    while (size) {
        ssize_t n = recv(fd, p, size, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n; size -= (size_t)n;
    }
    return 0;
}
static int send_packet(int fd, char kind, const char *payload) {
    size_t len = strlen(payload);
    if (len > 4095) return -1;
    uint32_t network_len = htonl((uint32_t)len);
    return send_bytes(fd, &kind, 1) || send_bytes(fd, &network_len, 4) ||
           send_bytes(fd, payload, len) ? -1 : 0;
}
static int recv_packet(int fd, char *payload, size_t capacity) {
    char kind;
    uint32_t network_len;
    if (recv_bytes(fd, &kind, 1) < 0 || recv_bytes(fd, &network_len, 4) < 0) return -1;
    uint32_t len = ntohl(network_len);
    if (len >= capacity || len > 4095) return -1;
    if (recv_bytes(fd, payload, len) < 0) return -1;
    payload[len] = 0;
    return kind;
}
/* Each peer renders the same host-generated battlefield on its own terminal.
 * T packets become combat-log entries after the first D (dashboard) packet. */
#define LOG_LINES 10
#define LOG_WIDTH 256
static int dashboard_mode;
static char dashboard[4096];
static char combat_log[LOG_LINES][LOG_WIDTH];
static char pending_log[LOG_WIDTH];
static size_t pending_length;
static int log_count, log_next, escape_state;

static void log_line(void) {
    if (!pending_length) return;
    pending_log[pending_length] = '\0';
    snprintf(combat_log[log_next], LOG_WIDTH, "%s", pending_log);
    log_next = (log_next + 1) % LOG_LINES;
    if (log_count < LOG_LINES) log_count++;
    pending_length = 0;
}

static void terminal_text(const char *text) {
    if (!dashboard_mode) { fputs(text, stdout); fflush(stdout); return; }
    /* Keep ANSI color codes in the log so combat entries match the status UI. */
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (escape_state == 1) {
            if (*p == '[') {
                if (pending_length < LOG_WIDTH - 1) pending_log[pending_length++] = 27;
                if (pending_length < LOG_WIDTH - 1) pending_log[pending_length++] = '[';
                escape_state = 2;
            } else escape_state = 0;
            continue;
        }
        if (escape_state == 2) {
            if (pending_length < LOG_WIDTH - 1) pending_log[pending_length++] = (char)*p;
            if (*p >= 0x40 && *p <= 0x7e) escape_state = 0;
            continue;
        }
        if (*p == 27) { escape_state = 1; continue; }
        if (*p == '\n') { log_line(); continue; }
        if (*p >= 32 && pending_length < LOG_WIDTH - 1)
            pending_log[pending_length++] = (char)*p;
    }
}

/* Repaint only at decision boundaries; never redraw while a user types. */
static void draw_dashboard(const char *prompt) {
    if (!dashboard_mode) return;
    log_line();
    struct winsize ws = {0};
    int rows = 32, cols = 100;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0) {
        if (ws.ws_row) rows = ws.ws_row;
        if (ws.ws_col) cols = ws.ws_col;
    }
    int board_rows = 0, board_width = 0, width = 0;
    /* SGR escape sequences occupy bytes but no terminal columns. */
    for (const char *p = dashboard; *p; p++) {
        if (*p == '\033' && p[1] == '[') {
            p += 2;
            while (*p && !(*p >= 0x40 && *p <= 0x7e)) p++;
            if (!*p) break;
        } else if (*p == '\n') {
            board_rows++;
            if (width > board_width) board_width = width;
            width = 0;
        } else width++;
    }
    if (width) { board_rows++; if (width > board_width) board_width = width; }
    int fixed = isatty(STDOUT_FILENO) && rows >= board_rows + 4 && cols > board_width;
    int visible = fixed ? rows - board_rows - 3 : LOG_LINES;
    if (visible > LOG_LINES) visible = LOG_LINES;
    if (fixed) fputs("\033[2J\033[H", stdout);
    else fputs("\n", stdout);
    fputs(dashboard, stdout);
    fputs(CLR_RESET, stdout);
    if (fixed) fprintf(stdout, "\033[%d;1H", rows - visible - 2);
    fputs(CLR_DIM "--- RECENT COMBAT ---" CLR_RESET "\n", stdout);
    int shown = log_count < visible ? log_count : visible;
    for (int i = shown; i > 0; i--) {
        const char *line = combat_log[(log_next - i + LOG_LINES) % LOG_LINES];
        /* Combat entries are short; print the complete ANSI sequence intact. */
        fputs(line, stdout);
        fputc('\n', stdout);
    }
    if (fixed) fprintf(stdout, "\033[%d;1H\033[2K", rows - 1);
    if (prompt) {
        while (*prompt == '\n') prompt++;
        fputs(CLR_CYAN, stdout); fputs(prompt, stdout); fputs(CLR_RESET, stdout);
    }
    fflush(stdout);
}

static void receive_dashboard(const char *text) {
    dashboard_mode = 1;
    snprintf(dashboard, sizeof dashboard, "%s", text);
    draw_dashboard("Waiting for game input...");
}

/* Defined below the ability table, where the game types are available. */
static void publish_dashboard(void);

static int mirrored_printf(const char *format, ...) {
    char buffer[4096];
    va_list ap;
    va_start(ap, format);
    int n = vsnprintf(buffer, sizeof buffer, format, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof buffer) connection_lost();
    terminal_text(buffer);
    if (send_packet(peer_fd, 'T', buffer) < 0) connection_lost();
    return n;
}
static int local_choice(const char *prompt, int min, int max) {
    char line[100], extra;
    int value;
    while (1) {
        if (dashboard_mode) draw_dashboard(prompt);
        else {
            fputs(CLR_CYAN, stdout);
            fputs(prompt, stdout);
            fputs(CLR_RESET, stdout);
            fflush(stdout);
        }
        if (!fgets(line, sizeof line, stdin)) return -1;
        if (sscanf(line, "%d %c", &value, &extra) == 1 && value >= min && value <= max) return value;
        if (dashboard_mode) {
            char msg[80];
            snprintf(msg, sizeof msg, "Invalid. Enter %d to %d.\n", min, max);
            terminal_text(msg);
        } else fprintf(stdout, CLR_RED "Invalid. Enter %d to %d." CLR_RESET "\n", min, max);
    }
}

/* Hidden 0/1 input (echo off). Only a lone "0" or "1" is accepted.
   Returns 0 or 1, or -1 if input ended. */
static struct termios saved_tio;
static int tio_saved = 0;
static void restore_echo(void)
{
    if (tio_saved) { tcsetattr(STDIN_FILENO, TCSADRAIN, &saved_tio); tio_saved = 0; }
}
static int hidden_side(const char *prompt)
{
    char line[64];
    int is_tty = isatty(STDIN_FILENO);
    for (;;) {
        fputs(CLR_CYAN, stdout);
        fputs(prompt, stdout);
        fputs(CLR_RESET, stdout);
        fflush(stdout);
        if (is_tty && tcgetattr(STDIN_FILENO, &saved_tio) == 0) {
            struct termios t = saved_tio;
            t.c_lflag &= ~(tcflag_t)(ECHO | ECHONL);
            tcsetattr(STDIN_FILENO, TCSAFLUSH, &t);   /* also drops type-ahead */
            tio_saved = 1;
        }
        char *ok = fgets(line, sizeof line, stdin);
        if (ok && !strchr(line, '\n')) {              /* overlong line: swallow the rest */
            int ch;
            while ((ch = getchar()) != '\n' && ch != EOF) {}
        }
        restore_echo();
        fputc('\n', stdout);                          /* Enter wasn't echoed */
        if (!ok) return -1;

        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        size_t n = strlen(s);
        while (n && (s[n-1] == '\n' || s[n-1] == '\r' || s[n-1] == ' ' || s[n-1] == '\t')) s[--n] = 0;
        if (n == 1 && (s[0] == '0' || s[0] == '1')) return s[0] - '0';
        fputs(CLR_RED "Invalid. Type only 0 or 1." CLR_RESET "\n", stdout);
    }
}

#define printf mirrored_printf

#define HP 1000
#define MAX_UNITS 7
#define NAME_SIZE 32

enum { GFL = 1, GI = 2, LC = 3 };

typedef struct {
    char name[NAME_SIZE];
    int hp, ammo, type, skillUsed, staggered;
} Unit;

typedef struct {
    char name[20];
    Unit units[MAX_UNITS];
    int size, defending;
    int buff;                    /* bonus damage added to every attack while the buff lasts */
    int buffTurns;               /* owner's turns remaining on the buff (0 = no buff) */
    int active;                  /* Genshin only: index of the on-field character */
    int skipPick;                /* Genshin only: pre-game pick already made, skip the first turn's prompt */
    int faction;                 /* GFL, GI or LC */
} Player;

const char *factionName[4] = {"", "Girls' Frontline", "Genshin Impact", "Limbus Company"};

const char *giNames[4][4] = {
    {"Hu Tao", "Wanderer", "Mavuika", "Flins"},
    {"Kaeya", "Yelan", "Ineffa", "Traveler"},
    {"Bennett", "Nicole", "Durin", "Columbina"},
    {"Barbara", "Kokomi", "Zhongli", "Furina"}
};
const char *giRole[4] = {"DPS", "Sub-DPS", "Support", "Sustain"};

const char *gflNames[6][5] = {
    {"M1911", "PPK", "Glock 17", "Colt Revolver", "Contender"},
    {"PPSh-41", "PP-2000", "PPS-43", "PP-19", "AK-74U"},
    {"G3", "StG44", "HK33", "G36", "HK416"},
    {"LWMMG", "M2HB", "M1919A4", "PK", "PKP"},
    {"Simonov", "M14", "SV-98", "Springfield", "WA2000"},
    {"M500", "M590", "SPAS-12", "M1014", "Saiga-12"}
};
const char *gflClass[6] = {"Pistol", "SMG", "AR", "MG", "Rifle", "Shotgun"};
const int gflDamage[6] = {100, 150, 200, 250, 300, 350};
const int gflAmmo[6] = {2, 4, 5, 3, 3, 3};   /* magazine size per class */

const char *sinnerNames[12] = {
    "Yi Sang", "Faust", "Don Quixote", "Ryoshu", "Meursault", "Gregor",
    "Hong Lu", "Ishmael", "Rodion", "Sinclair", "Outis", "Heathcliff"
};

/* Host-only references; the client receives formatted snapshots, not game state. */
static Player *battle_players;
static int battle_round;
static int battle_over;

/* ---------- helpers ---------- */

int readNumber(const char *prompt, int min, int max)
{
    if (dashboard_mode) publish_dashboard();
    if (active_player == 1) {
        char request[1024], reply[128], extra;
        int value;
        snprintf(request, sizeof request, "%d %d %s", min, max, prompt);
        for (;;) {
            if (send_packet(peer_fd, 'Q', request) < 0 || recv_packet(peer_fd, reply, sizeof reply) != 'N') connection_lost();
            if (sscanf(reply, "%d %c", &value, &extra) == 1 && value >= min && value <= max) return value;
            if (send_packet(peer_fd, 'T', CLR_RED "Invalid choice." CLR_RESET "\n") < 0) connection_lost();
        }
    }
    int value = local_choice(prompt, min, max);
    if (value < 0) connection_lost();
    return value;
}

int livingCount(const Player *p)
{
    int n = 0;
    for (int i = 0; i < p->size; i++) if (p->units[i].hp > 0) n++;
    return n;
}

static void printAbilityCompact(const Unit *u);   /* defined with the ability code below */

void showTeam(const Player *p)
{
    if (dashboard_mode) return;
    printf("\n" CLR_BOLD CLR_BLUE "--- %s (%s) ---" CLR_RESET "\n", p->name, factionName[p->faction]);
    if (p->buffTurns > 0)
        printf(CLR_MAGENTA "Active buff: +%d damage on attacks (%d turn%s left)" CLR_RESET "\n",
               p->buff, p->buffTurns, p->buffTurns == 1 ? "" : "s");
    for (int i = 0; i < p->size; i++) {
        const Unit *u = &p->units[i];
        printf("%d. %-14s HP:%s%4d%s", i + 1, u->name,
               u->hp <= 0 ? CLR_DIM : u->hp <= 300 ? CLR_RED : u->hp <= 600 ? CLR_YELLOW : CLR_GREEN,
               u->hp, CLR_RESET);
        if (p->faction == GFL) printf(" " CLR_CYAN "Ammo:%d/%d" CLR_RESET, u->ammo, gflAmmo[u->type]);
        int w = 0;   /* visible width of the status tags, so the ability column lines up */
        if (u->staggered) { printf(" " CLR_YELLOW "[STAGGERED]" CLR_RESET); w += 12; }
        if (p->faction == GI && p->active == i && u->hp > 0) { printf(" " CLR_GREEN "[ON FIELD]" CLR_RESET); w += 11; }
        if (u->hp <= 0) { printf(" " CLR_RED "[DEFEATED]" CLR_RESET); w += 11; }
        printf("%*s  ", 24 - w, "");
        printAbilityCompact(u);   /* far right: this unit's ability */
        printf("\n");
    }
}

int coinMatch(void)
{
    int mine = readNumber("Pick coin (1=Tails, 2=Heads): ", 1, 2) - 1;
    int cpu = rand() % 2;
    printf("%s coin toss (%s): ", battle_players ? battle_players[active_player].name : "CPU", cpu ? "Heads" : "Tails");
    if (mine == cpu) { printf(CLR_GREEN CLR_BOLD "MATCH!" CLR_RESET "\n"); return 1; }
    printf(CLR_RED "no match." CLR_RESET "\n");
    return 0;
}

/* Applies damage with defense (blocked) and stagger (+50%) modifiers. */
void hit(const Unit *attacker, Player *d, int i, int dmg)
{
    Unit *t = &d->units[i];
    int before = t->hp;

    /* Block: a defending player takes no damage from ANY source
       (basic attacks and abilities both land here). Return early so
       nothing below can run: no stagger multiplier, no HP change,
       no stagger trigger. */
    if (d->defending) {
        printf(CLR_CYAN "%s -> %s: BLOCKED (HP %d)" CLR_RESET "\n",
               attacker->name, t->name, t->hp);
        return;
    }

    if (t->staggered) dmg = dmg * 3 / 2;
    if (dmg > t->hp) dmg = t->hp;
    t->hp -= dmg;
    int newly_staggered = d->faction == LC && before > 500 && t->hp > 0 && t->hp <= 500;
    if (newly_staggered) t->staggered = 1;
    const char *hp_color = t->hp <= 300 ? CLR_RED : t->hp <= 600 ? CLR_YELLOW : CLR_GREEN;
    printf("%s%s -> %s: %d DMG (%d -> %d HP)%s%s\n",
           hp_color, attacker->name, t->name, dmg, before, t->hp,
           t->hp == 0 ? " [DEFEATED]" : newly_staggered ? " [STAGGERED]" : "",
           CLR_RESET);
}

/* Attack damage including the support buff.
   The buff applies to every attack while it lasts; its duration is counted
   in the owner's turns (see tickBuff), not in hits. */
int withBuff(const Player *a, int dmg)
{
    return a->buffTurns > 0 ? dmg + a->buff : dmg;
}

/* Called once at the end of each of the owner's turns: counts the buff down. */
void tickBuff(Player *a)
{
    if (a->buffTurns <= 0) return;
    if (--a->buffTurns == 0) {
        a->buff = 0;
        printf("\n" CLR_DIM "%s's attack buff has worn off." CLR_RESET "\n", a->name);
    }
}

/* Genshin defenders can only be hit on their on-field character.
   Returns that index, or -1 for other factions. */
int lockedTarget(const Player *d)
{
    return d->faction == GI ? d->active : -1;
}

/* Can the attacker still hit anything? A dead on-field character ends the attack turn. */
int targetable(const Player *d)
{
    int t = lockedTarget(d);
    return t >= 0 ? d->units[t].hp > 0 : livingCount(d) > 0;
}

int chooseTarget(Player *d, const char *prompt)
{
    int locked = lockedTarget(d);
    if (locked >= 0) {
        return locked;
    }
    while (1) {
        showTeam(d);
        int c = readNumber(prompt, 1, d->size) - 1;
        if (d->units[c].hp > 0) return c;
        printf(CLR_RED "That target is defeated." CLR_RESET "\n");
    }
}


/* needSkill=1 -> must still have its ability available (shows the ability tab) */
int chooseUnit(Player *p, int needSkill)
{
    while (1) {
        if (!needSkill) showTeam(p);   /* ability picks use the list already on screen */
        int c = readNumber("Choose your unit: ", 1, p->size) - 1;
        if (p->units[c].hp <= 0) printf(CLR_RED "That unit is defeated." CLR_RESET "\n");
        else if (needSkill && p->units[c].skillUsed) printf(CLR_YELLOW "Ability already used." CLR_RESET "\n");
        else return c;
    }
}

/* Genshin: pick the on-field character (pre-game and every turn) */
void chooseActive(Player *p, const char *message)
{
    printf("\n" CLR_BOLD "%s, %s" CLR_RESET "\n", p->name, message);
    p->active = chooseUnit(p, 0);
    printf(CLR_GREEN "%s takes the field!" CLR_RESET "\n", p->units[p->active].name);
}

/* ---------- abilities: three effects, one table entry per character ---------- */

/* value = the effect's main number (damage / bonus damage / HP),
   turns = duration in the owner's turns (only used by BUFF effects) */
typedef void (*AbilityFn)(Player *a, Player *d, Unit *u, int value, int turns);

/* ATTACK ALL: hit every living enemy for `value` damage (Genshin: only the on-field character) */
static void fx_attackAll(Player *a, Player *d, Unit *u, int value, int turns)
{
    (void)a; (void)turns;
    int locked = lockedTarget(d);
    if (locked >= 0) { hit(u, d, locked, value); return; }
    for (int t = 0; t < d->size; t++)
        if (d->units[t].hp > 0) hit(u, d, t, value);
}

/* ATTACK BUFF: team deals +`value` damage on every attack for `turns` of its own turns.
   The turn it is cast on counts as the first turn. Recasting refreshes it. */
static void fx_attackBuff(Player *a, Player *d, Unit *u, int value, int turns)
{
    (void)d; (void)u;
    a->buff = value;
    a->buffTurns = turns;
    printf(CLR_MAGENTA "Team gets +%d damage on attacks for %d turn%s!" CLR_RESET "\n",
           value, turns, turns == 1 ? "" : "s");
}

/* HEAL ALL: heal every living ally for `value` HP (capped at max HP) */
static void fx_healAll(Player *a, Player *d, Unit *u, int value, int turns)
{
    (void)d; (void)u; (void)turns;
    for (int i = 0; i < a->size; i++)
        if (a->units[i].hp > 0) {
            a->units[i].hp += value;
            if (a->units[i].hp > HP) a->units[i].hp = HP;
        }
    printf(CLR_GREEN "Party healed by up to %d HP." CLR_RESET "\n", value);
}

typedef struct {
    const char *name;
    AbilityFn fn;
    int value;     /* ALL = damage, BUFF = bonus damage, HEAL = HP restored */
    int turns;     /* BUFF = duration in turns (ignored by ALL and HEAL) */
} Ability;

typedef struct { const char *owner; Ability ab; } AbilityEntry;

/* shorthand: pick the effect by name, set its numbers */
#define ALL(owner, nm, dmg)          {owner, {nm, fx_attackAll,  dmg, 0}}
#define BUFF(owner, nm, dmg, turns)  {owner, {nm, fx_attackBuff, dmg, turns}}
#define HEAL(owner, nm, hp)          {owner, {nm, fx_healAll,    hp,  0}}

static const AbilityEntry abilityTable[] = {
    /* Genshin Impact */
    ALL ("Hu Tao",    "Spirit Soother",     300),
    ALL ("Wanderer",  "Kyougen",            250),
    ALL ("Mavuika",   "Fighting Spirit",    280),
    ALL ("Flins",     "Thunder Verdict",    260),
    /* Sub-DPS */
    ALL ("Kaeya",     "Frostgnaw",          180),
    ALL ("Yelan",     "Lingering Lifeline", 200),
    BUFF("Ineffa",    "Cleaning Mode",      100, 2),
    ALL ("Traveler",  "Starfall",           220),
    /* Support */
    BUFF("Bennett",   "Fantastic Voyage",   100, 3),
    BUFF("Nicole",    "Hidden Stash",       100, 4),
    BUFF("Durin",     "Dragon Tempest",     100, 3),
    HEAL("Columbina", "Moon Lullaby",       200),
    /* Sustain */
    HEAL("Barbara",   "Melody Loop",        250),
    HEAL("Kokomi",    "Bake-Kurage",        300),
    HEAL("Zhongli",   "Dominus Lapidis",    150),
    HEAL("Furina",    "Salon Solitaire",    250),

    /* Girls' Frontline - Pistols */
    /* Pistols */
    HEAL("M1911",         "Field Medic",     150),
    BUFF("PPK",           "Focus",           100, 2),
    ALL ("Glock 17",      "Rapid Fire",      120),
    BUFF("Colt Revolver", "Six Shooter",     100, 3),
    ALL ("Contender",     "Hand Cannon",     180),
    /* SMGs */
    ALL ("PPSh-41",       "Drum Spray",      150),
    ALL ("PP-2000",       "Double Tap",      130),
    BUFF("PPS-43",        "Flanking",        100, 2),
    ALL ("PP-19",         "Bizon Burst",     140),
    ALL ("AK-74U",        "Close Quarters",  160),
    /* ARs */
    BUFF("G3",            "Steady Aim",      100, 3),
    BUFF("StG44",         "Rally",           100, 4),
    HEAL("HK33",          "Covering Fire",   200),
    ALL ("G36",           "Battle Rifle",    170),
    BUFF("HK416",         "Spec Ops",        100, 3),
    /* MGs */
    ALL ("LWMMG",         "Suppression",     130),
    ALL ("M2HB",          "Heavy Barrage",   200),
    HEAL("M1919A4",       "Belt Feed",       150),
    ALL ("PK",            "Walking Fire",    160),
    BUFF("PKP",           "Overwatch",       100, 4),
    /* Rifles */
    ALL ("Simonov",       "Semi-Auto",       150),
    BUFF("M14",           "Marksman",        100, 3),
    ALL ("SV-98",         "Snipe",           220),
    BUFF("Springfield",   "Bolt Action",     100, 2),
    ALL ("WA2000",        "Headshot",        240),
    /* Shotguns */
    ALL ("M500",          "Buckshot",        200),
    BUFF("M590",          "Breaching Round", 100, 2),
    ALL ("SPAS-12",       "Dual Mode",       180),
    ALL ("M1014",         "Point Blank",     230),
    HEAL("Saiga-12",      "Combat Stims",    150),

    /* Limbus Company */
    ALL ("Yi Sang",     "Crimson Slash",  220),
    HEAL("Faust",       "Mend",           250),
    BUFF("Don Quixote", "Charge!",        100, 3),
    ALL ("Ryoshu",      "Brush Stroke",   200),
    HEAL("Meursault",   "Indifference",   150),
    ALL ("Gregor",      "Hunger",         180),
    BUFF("Hong Lu",     "Flowing Strike", 100, 3),
    ALL ("Ishmael",     "Tide Crash",     210),
    ALL ("Rodion",      "Axe Swing",      200),
    BUFF("Sinclair",    "Resolve",        100, 4),
    ALL ("Outis",       "Silent Shot",    190),
    ALL ("Heathcliff",  "Wild Rampage",   240),
};

static const Ability defaultAbility = {"Strike", fx_attackAll, 150, 0};

static const Ability *abilityFor(const Unit *u)
{
    for (size_t i = 0; i < sizeof abilityTable / sizeof abilityTable[0]; i++)
        if (strcmp(abilityTable[i].owner, u->name) == 0) return &abilityTable[i].ab;
    return &defaultAbility;   /* unknown name -> safe fallback */
}

/* the one entry point every faction uses */
void castAbility(Player *a, Player *d, Unit *u)
{
    const Ability *ab = abilityFor(u);
    u->skillUsed = 1;
    printf(CLR_MAGENTA "%s uses %s!" CLR_RESET "\n", u->name, ab->name);
    ab->fn(a, d, u, ab->value, ab->turns);
}

/* ---------- ability tab UI ---------- */

/* label, color and effect text, derived from the ability's effect function */
static void abilityInfo(const Ability *ab, const char **label, const char **color,
                        char *text, size_t n)
{
    if (ab->fn == fx_attackAll) {
        *label = "ATTACK ALL"; *color = CLR_RED;
        snprintf(text, n, "%d damage to every enemy", ab->value);
    } else if (ab->fn == fx_attackBuff) {
        *label = "ATK BUFF";   *color = CLR_MAGENTA;
        snprintf(text, n, "+%d damage for %d turns", ab->value, ab->turns);
    } else {
        *label = "HEAL ALL";   *color = CLR_GREEN;
        snprintf(text, n, "+%d HP to every ally", ab->value);
    }
}

/* one-line ability summary for the far right of the team list */
static void printAbilityCompact(const Unit *u)
{
    const Ability *ab = abilityFor(u);
    const char *label, *color;
    char text[64], effect[24];
    abilityInfo(ab, &label, &color, text, sizeof text);
    if (ab->fn == fx_attackAll)       snprintf(effect, sizeof effect, "%d dmg all", ab->value);
    else if (ab->fn == fx_attackBuff) snprintf(effect, sizeof effect, "+%d dmg %dt", ab->value, ab->turns);
    else                              snprintf(effect, sizeof effect, "+%d HP all", ab->value);

    printf("%s[%-10s]" CLR_RESET " %-18s %-13s ", color, label, ab->name, effect);
    if (u->hp <= 0)        printf(CLR_DIM   "[N/A]"   CLR_RESET);
    else if (u->skillUsed) printf(CLR_DIM   "[USED]"  CLR_RESET);
    else                   printf(CLR_GREEN "[READY]" CLR_RESET);
}

/* Snapshot contains ANSI SGR colors, bounded by the existing frame limit. */
static void snapshot_append(char *out, size_t cap, const char *fmt, ...) {
    size_t used = strlen(out);
    if (used >= cap - 1) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(out + used, cap - used, fmt, ap);
    va_end(ap);
}

static void publish_dashboard(void) {
    if (!battle_players) return;
    char out[4096] = "";
    if (battle_over)
        snapshot_append(out, sizeof out, CLR_BOLD CLR_CYAN "FRONTLINE COMPANY IMPACT | MATCH OVER | %s WINS" CLR_RESET "\n",
            livingCount(&battle_players[0]) ? battle_players[0].name : battle_players[1].name);
    else
        snapshot_append(out, sizeof out, CLR_BOLD CLR_CYAN "FRONTLINE COMPANY IMPACT | ROUND %d | PLAYER %d'S TURN" CLR_RESET "\n",
            battle_round, active_player + 1);
    for (int k = 0; k < 2; k++) {
        const Player *p = &battle_players[k];
        snapshot_append(out, sizeof out, CLR_BOLD CLR_BLUE "PLAYER %d - %s" CLR_RESET "%s", k + 1, factionName[p->faction],
            !battle_over && k == active_player ? CLR_YELLOW " [ACTIVE]" CLR_RESET : "");
        if (p->defending) snapshot_append(out, sizeof out, CLR_CYAN " [DEF]" CLR_RESET);
        if (p->buffTurns > 0) snapshot_append(out, sizeof out, CLR_MAGENTA " +%d ATK/%dT" CLR_RESET, p->buff, p->buffTurns);
        snapshot_append(out, sizeof out, "\n");
        for (int i = 0; i < p->size; i++) {
            const Unit *u = &p->units[i];
            char ammo[16] = "-", bar[11], effect[24];
            int filled = (u->hp + 99) / 100;
            if (filled > 10) filled = 10;
            for (int j = 0; j < 10; j++) bar[j] = j < filled ? '#' : '.';
            bar[10] = 0;
            if (p->faction == GFL) snprintf(ammo, sizeof ammo, "%d/%d", u->ammo, gflAmmo[u->type]);
            const char *hp_color = u->hp <= 0 ? CLR_DIM : u->hp <= 300 ? CLR_RED : u->hp <= 600 ? CLR_YELLOW : CLR_GREEN;
            const char *status = "-", *status_color = CLR_DIM;
            if (u->hp <= 0) { status = "DEFEATED"; status_color = CLR_RED; }
            else if (u->staggered) { status = "STAGGERED"; status_color = CLR_YELLOW; }
            else if (p->faction == GI && p->active == i) { status = "ON FIELD"; status_color = CLR_GREEN; }
            const Ability *ab = abilityFor(u);
            const char *label, *ability_color;
            char description[64];
            abilityInfo(ab, &label, &ability_color, description, sizeof description);
            if (ab->fn == fx_attackAll) snprintf(effect, sizeof effect, "%d dmg", ab->value);
            else if (ab->fn == fx_attackBuff) snprintf(effect, sizeof effect, "+%d/%dT", ab->value, ab->turns);
            else snprintf(effect, sizeof effect, "+%d HP", ab->value);
            const char *ready = u->hp <= 0 ? "N/A" : u->skillUsed ? "USED" : "READY";
            snapshot_append(out, sizeof out,
                "%d. %s%-14s" CLR_RESET " %s[%s] %4d" CLR_RESET " " CLR_CYAN "%-3s" CLR_RESET
                " %s%-9s" CLR_RESET " %s%-10s" CLR_RESET " %-18s %-7s %s[%s]" CLR_RESET "\n",
                i + 1, u->hp <= 0 ? CLR_DIM : CLR_MAGENTA, u->name,
                hp_color, bar, u->hp, ammo, status_color, status,
                ability_color, label, ab->name, effect,
                u->hp <= 0 || u->skillUsed ? CLR_DIM : CLR_GREEN, ready);
        }
    }
    receive_dashboard(out);
    if (send_packet(peer_fd, 'D', out) < 0) connection_lost();
}

/* GFL / LC: pick any living unit whose ability is still available */
void useAbility(Player *a, Player *d)
{
    int any = 0;
    for (int i = 0; i < a->size; i++)
        if (a->units[i].hp > 0 && !a->units[i].skillUsed) any = 1;
    if (!any) { printf(CLR_YELLOW "No abilities left." CLR_RESET "\n"); return; }

    int chosen = chooseUnit(a, 1);
    castAbility(a, d, &a->units[chosen]);
}

/* ---------- gacha ---------- */

int isDuplicate(const Player *p, int count, const char *name)
{
    for (int j = 0; j < count; j++)
        if (strcmp(p->units[j].name, name) == 0) return 1;
    return 0;
}

void setupTeam(Player *p)
{
    Unit *u;
    int faction = p->faction;
    p->active = -1;   /* nobody is on the field until the Genshin player chooses */
    if (faction == GI) p->size = 4;
    else if (faction == GFL) p->size = 5;
    else p->size = 7;

    for (int i = 0; i < p->size; i++) {
        u = &p->units[i];
        memset(u, 0, sizeof *u);
        u->hp = HP;
        u->ammo = -1;

        if (faction == GI) {
            int role = readNumber("\nRole: 1 DPS, 2 Sub-DPS, 3 Support, 4 Sustain: ", 1, 4) - 1;
            int pick;
            do {
                int r = rand() % 100;   /* 40/30/20/10 weighted pull */
                pick = r < 40 ? 0 : r < 70 ? 1 : r < 90 ? 2 : 3;
            } while (isDuplicate(p, i, giNames[role][pick]));
            snprintf(u->name, NAME_SIZE, "%s", giNames[role][pick]);
            u->type = role;
            printf("%s pulled " CLR_MAGENTA CLR_BOLD "%s" CLR_RESET " (%s)!\n", p->name, u->name, giRole[role]);
        } else if (faction == GFL) {
            int type = readNumber("\nClass: 1 Pistol, 2 SMG, 3 AR, 4 MG, 5 Rifle, 6 Shotgun: ", 1, 6) - 1;
            int pick;
            do pick = rand() % 5;
            while (isDuplicate(p, i, gflNames[type][pick]));
            snprintf(u->name, NAME_SIZE, "%s", gflNames[type][pick]);
            u->type = type;
            u->ammo = gflAmmo[type];
            printf("%s pulled " CLR_MAGENTA CLR_BOLD "%s" CLR_RESET " (%s)!\n", p->name, u->name, gflClass[type]);
        } else {
            printf("\nAvailable Sinners:\n");
            for (int j = 0; j < 12; j++) printf("%2d. %s\n", j + 1, sinnerNames[j]);
            int pick;
            while (1) {
                pick = readNumber("Select Sinner: ", 1, 12) - 1;
                if (!isDuplicate(p, i, sinnerNames[pick])) break;
                printf("Already selected.\n");
            }
            snprintf(u->name, NAME_SIZE, "%s", sinnerNames[pick]);
        }
    }
}

/* ---------- GFL / LC attacks ---------- */

void attackGFL(Player *a, Player *d)
{
    printf("\nYour T-Dolls fire automatically by class.\n");
    int success = coinMatch();   /* one flip for the whole team */

    for (int i = 0; i < a->size && targetable(d); i++) {
        Unit *u = &a->units[i];
        if (u->hp <= 0) continue;

        if (u->ammo == 0) {
            printf(CLR_YELLOW "%s is out of ammo and reloads." CLR_RESET "\n", u->name);
            u->ammo = gflAmmo[u->type];
            continue;
        }

        /* Genshin: forced on-field target. Otherwise same class first, then first living enemy. */
        int t = lockedTarget(d);
        for (int j = 0; j < d->size && t < 0; j++)
            if (d->faction == GFL && d->units[j].hp > 0 && d->units[j].type == u->type) t = j;
        for (int j = 0; j < d->size && t < 0; j++)
            if (d->units[j].hp > 0) t = j;

        u->ammo--;
        if (success) {
            hit(u, d, t, withBuff(a, gflDamage[u->type]));
        } else printf(CLR_DIM "%s misses %s." CLR_RESET "\n", u->name, d->units[t].name);
    }
}


void attackLC(Player *a, Player *d)
{
    printf("\nYour Sinners attack together.\n");
    int success = coinMatch();

    for (int i = 0; i < a->size && targetable(d); i++) {
        Unit *u = &a->units[i];

        if (u->hp <= 0) continue;

        if (u->staggered) {
            printf(CLR_YELLOW "%s is staggered and misses this turn." CLR_RESET "\n", u->name);
            continue;
        }

        if (success) {
            char prompt[96];
            snprintf(prompt, sizeof prompt, "%s: choose enemy target: ", u->name);
            int t = chooseTarget(d, prompt);
            hit(u, d, t, withBuff(a, 150));
        } else {
            printf(CLR_DIM "%s: missed." CLR_RESET "\n", u->name);
        }
    }
}


/* Clear Stagger after the affected player's next completed turn,
   whether they attacked, defended, or used abilities. */
void tickStagger(Player *p)
{
    if (p->faction != LC) return;
    for (int i = 0; i < p->size; i++) {
        Unit *u = &p->units[i];
        if (!u->staggered) continue;
        u->staggered = 0;
        if (u->hp > 0)
            printf(CLR_GREEN "%s recovers from Stagger." CLR_RESET "\n", u->name);
    }
}

/* ---------- Genshin ---------- */

void attackGI(Player *a, Player *d, Unit *u)
{
    int base = u->type == 0 ? 200 : u->type == 1 ? 150 : 100;
    printf("\n%s attacks every enemy!\n", u->name);
    int success = coinMatch();   /* one flip for the whole attack */
    int locked = lockedTarget(d);
    for (int t = 0; t < d->size; t++) {
        if (d->units[t].hp <= 0 || (locked >= 0 && t != locked)) continue;
        if (success) hit(u, d, t, withBuff(a, base));
        else printf(CLR_DIM "%s -> %s: missed." CLR_RESET "\n", u->name, d->units[t].name);
    }
}

void turnGI(Player *a, Player *d)
{
    a->defending = 0;
    /* choose the on-field character every turn, except the first turn when the
       pre-game pick is still standing (they already chose it) */
    if (a->skipPick && a->units[a->active].hp > 0)
        printf(CLR_GREEN "%s stays on the field." CLR_RESET "\n", a->units[a->active].name);
    else
        chooseActive(a, "choose the character you send out this turn.");
    a->skipPick = 0;
    Unit *u = &a->units[a->active];

    while (1) {
        int c = readNumber("1 Attack, 2 Defend, 3 Ability: ", 1, 3);
        if (c == 3) {
            /* any living teammate's ability can be used, on-field or not */
            showTeam(a);
            useAbility(a, d);
            if (!targetable(d)) return;
            continue;                         /* abilities don't end the round */
        }
        if (c == 2) {
            if (coinMatch()) { a->defending = 1; printf(CLR_CYAN "Defending! No Damage Will Be Taken!" CLR_RESET "\n"); }
            else printf(CLR_RED "Defense failed." CLR_RESET "\n");
            return;
        }
        attackGI(a, d, u);
        return;
    }
}

/* ---------- GFL / LC turn ---------- */

void turn(Player *a, Player *d)
{
    a->defending = 0;   /* defend lasts until the owner's next turn */
    while (1) {
        int c = readNumber("\n1 Attack, 2 Defend, 3 Ability: ", 1, 3);
        if (c == 3) {
            useAbility(a, d);
            if (!targetable(d)) return;
            continue;           /* abilities don't end the round */
        }
        if (c == 2) {
            if (coinMatch()) { a->defending = 1; printf(CLR_CYAN "Defending! No Damage Will Be Taken!." CLR_RESET "\n"); }
            else printf(CLR_RED "Defense failed." CLR_RESET "\n");
            return;
        }
        if (a->faction == GFL) attackGFL(a, d);
        else attackLC(a, d);
        return;
    }
}

/* ---------- main ---------- */

/* Asks the current active_player for a secret 0/1 (works for host and client). */
static int readCoinSide(const char *prompt)
{
    if (active_player == 1) {
        char reply[64];
        for (;;) {
            if (send_packet(peer_fd, 'H', prompt) < 0 || recv_packet(peer_fd, reply, sizeof reply) != 'N') connection_lost();
            if ((reply[0] == '0' || reply[0] == '1') && reply[1] == 0) return reply[0] - '0';
            if (send_packet(peer_fd, 'T', CLR_RED "Invalid. Type only 0 or 1." CLR_RESET "\n") < 0) connection_lost();
        }
    }
    int v = hidden_side(prompt);
    if (v < 0) connection_lost();
    return v;
}

/* Both players secretly pick a side; whoever matches the coin goes first.
   If both or neither match, flip again until exactly one player is right. */
static int coinTossForFirst(Player players[2])
{
    printf("\n" CLR_BOLD CLR_YELLOW "========== COIN TOSS ==========" CLR_RESET "\n");
    printf("Only luck would save you now.\n");
    for (;;) {
        int pick[2];
        for (int i = 0; i < 2; i++) {
            active_player = i;
            printf("\n%s, make your pick.\n", players[i].name);
            pick[i] = readCoinSide("Choose 0 or 1 for heads or tails (0 = Tails, 1 = Heads): ");
            printf(CLR_DIM "%s has decided their fate." CLR_RESET "\n", players[i].name);
        }
        int coin = rand() % 2;
        printf("\nThe coin lands on: " CLR_BOLD "%s" CLR_RESET "\n", coin ? "Heads" : "Tails");
        int right[2];
        for (int i = 0; i < 2; i++) {
            right[i] = pick[i] == coin;
            printf("%s chose %s -> %s\n", players[i].name, pick[i] ? "Heads" : "Tails",
                   right[i] ? CLR_GREEN "correct" CLR_RESET : CLR_RED "wrong" CLR_RESET);
        }
        if (right[0] != right[1]) {
            int winner = right[0] ? 0 : 1;
            printf(CLR_BOLD CLR_GREEN "%s wins the toss and goes first!" CLR_RESET "\n", players[winner].name);
            return winner;
        }
        printf(CLR_YELLOW "%s Thus their luck is clashing..." CLR_RESET "\n", right[0] ? "Both were right!" : "Both were wrong!");
    }
}

static int host_game(int fd)
{
    peer_fd = fd;
    srand((unsigned int)(getpid() ^ (unsigned int)time(NULL)));
    printf(CLR_BOLD CLR_CYAN "====================================" CLR_RESET "\n");
    printf(CLR_BOLD CLR_MAGENTA "      FRONTLINE COMPANY IMPACT" CLR_RESET "\n");
    printf(CLR_BOLD CLR_CYAN "====================================" CLR_RESET "\n");
    Player players[2] = {0};
    strcpy(players[0].name, "Player 1");
    strcpy(players[1].name, "Player 2");
    for (int i = 0; i < 2; i++) {
        active_player = i;
        printf("\n%s, choose your faction:\n", players[i].name);
        printf("1. Girls' Frontline\n2. Genshin Impact\n3. Limbus Company\n");
        players[i].faction = readNumber("Faction: ", 1, 3);
    }
    for (int i = 0; i < 2; i++) {
        active_player = i;
        printf("\n%s (%s), build your team.\n", players[i].name, factionName[players[i].faction]);
        setupTeam(&players[i]);
        showTeam(&players[i]);
    }
    /* Genshin players must choose who takes the field first, before the game starts */
    for (int i = 0; i < 2; i++) {
        if (players[i].faction != GI) continue;
        active_player = i;
        chooseActive(&players[i], "choose the character you send out first.");
        players[i].skipPick = 1;
    }
    /* toss happens only after any Genshin player has picked their opening character */
    int cur = coinTossForFirst(players);
    battle_players = players;
    for (int round = 1; livingCount(&players[0]) && livingCount(&players[1]); round++) {
        battle_round = round;
        active_player = cur;
        Player *a = &players[cur], *d = &players[1 - cur];
        if (!dashboard_mode) publish_dashboard();
        printf(CLR_BOLD CLR_CYAN "%s's turn begins." CLR_RESET "\n", a->name);
        if (a->faction == GI) turnGI(a, d);
        else turn(a, d);
        tickBuff(a);   /* buff duration drops by one per turn of its owner */
        tickStagger(a); /* Stagger expires after the affected player finishes a turn */
        cur = 1 - cur;
    }
    printf("\n" CLR_BOLD CLR_YELLOW "========== MATCH OVER ==========" CLR_RESET "\n");
    printf(CLR_BOLD CLR_GREEN "%s WINS!" CLR_RESET "\n", livingCount(&players[0]) ? players[0].name : players[1].name);
    battle_over = 1;
    publish_dashboard();
    draw_dashboard("Match complete.\n");
    battle_players = NULL;
    if (send_packet(fd, 'E', "Match complete") < 0) connection_lost();
    return 0;
}

static int client_game(int fd)
{
    char message[4096];
    for (;;) {
        int kind = recv_packet(fd, message, sizeof message);
        if (kind == 'T') { terminal_text(message); }
        else if (kind == 'D') { receive_dashboard(message); }
        else if (kind == 'Q') {
            int low, high, offset = 0;
            if (sscanf(message, "%d %d %n", &low, &high, &offset) != 2 || offset == 0 || low > high) return -1;
            int choice = local_choice(message + offset, low, high);
            if (choice < 0) return -1;
            char answer[64];
            snprintf(answer, sizeof answer, "%d", choice);
            if (send_packet(fd, 'N', answer) < 0) return -1;
        } else if (kind == 'H') {
            int side = hidden_side(message);
            if (side < 0) return -1;
            char answer[16];
            snprintf(answer, sizeof answer, "%d", side);
            if (send_packet(fd, 'N', answer) < 0) return -1;
        } else if (kind == 'E') { draw_dashboard("Match complete.\n"); return 0; }
        else return -1;
    }
}

int main(int argc, char **argv)
{
    if (argc != 3 && argc != 4) { // Checks if  the user correctly enters 3 or 4 arguments
        fprintf(stderr, "Usage: %s host PORT | %s join HOST_IP PORT\n", argv[0], argv[0]);
        return 1;
    }
    char *end; // An integral variable for the succeeding strtol() function
    const char *port_text = argc == 3 ? argv[2] : argv[3]; // First storage for the inputted port number, inside a string literal.
    long port = strtol(port_text, &end, 10); // This is where the inputted port number is then stored in the long variable `port`

    if (!*port_text || *end || port < 1 || port > 65535) { // Checks if inputted port is valid. Refer to Canvas Documentation for details.
        fputs("Invalid port.\n", stderr); return 1;
    }

    int is_host = argc == 3 && strcmp(argv[1], "host") == 0; // Assigns `1` if command executed is valid and entered by Host. Otherwise, `0`.
    int is_client = argc == 4 && strcmp(argv[1], "join") == 0; // Assigns `1` if command executed is valid and entered by Client. Otherwise, `0`.

    if (!is_host && !is_client) { // Checks if command is invalid
        fputs("Expected host or join mode.\n", stderr); return 1;
    }

    signal(SIGPIPE, SIG_IGN); // Ignore SIGPIPE signal by Operating System
    int fd = is_host ? create_server((unsigned short)port) : join_server(argv[2], (unsigned short)port); // Identifier for socket within the process. Depends on whether user is Host or Client.

    if (fd < 0) { perror("Connection setup failed"); return 1; } // Return error if fd is invalid

    puts(CLR_GREEN "Connected!" CLR_RESET);
    int result = is_host ? host_game(fd) : client_game(fd);

    if (result < 0) fputs("Game stopped: disconnect, invalid message, or input ended.\n", stderr);

    close(fd);
    return result < 0 ? 1 : 0;
}