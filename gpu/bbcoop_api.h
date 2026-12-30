/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Dynamic C ABI boundary between bb_vulkan (host runtime + overlay) and the optional
 * Yharnam Together Seamless Co-op module (libbbcoop.so / bbcoop.dll).
 * Derived from gpu/bbcoop/vendor/bbcoop.h so Offline and Offline Chalice modes load
 * zero co-op code and add 0 bytes to libbbgpu.so static PT_TLS. */
#ifndef BBCOOP_API_H
#define BBCOOP_API_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BBCOOP_ABI_VERSION 1

typedef struct BbCoopHost {
    uint32_t abi; /* BBCOOP_ABI_VERSION */
    const uint64_t *(*memory_generation)(void);
    int (*memory_protection)(uintptr_t address, uintptr_t *start, uintptr_t *end, uint32_t *prot);
    int32_t (*trophy_unlock_from_party)(int32_t trophy_id);
    void *(*low_map)(uint64_t size, int prot);
    void (*keep_guest_code_writable)(void);
} BbCoopHost;

/* A segment of the game's image (its address, size, flags: 1 execute, 2 write, 4 read), for the
 * co-op code's memory checks. Called for each segment before bbcoop_install. */


/* The co-op patches and hooks go into the eboot (image offset 0, eboot_size bytes) when
 * SHADPS4_BLOODBORNE_SEAMLESS_COOP=1 (SHADPS4_BLOODBORNE_RE_TRACE=1: the trace hooks). Called
 * after relocation and the image patches, while the image is still writable. The hooks'
 * trampolines go to `code`, executable memory within 2 GiB of the image. */


/* A fatal exception (Windows: its EXCEPTION_POINTERS) is ending the process: the crash report
 * (user/log/crash-*.txt and .dmp). */


/* The window is closing: a game whose thread has stopped ticking writes a freeze report
 * (user/log/freeze-*.txt and .dmp) first. */


/* Autoplay (SHADPS4_BLOODBORNE_AUTOPLAY, the rig's scripted tests): the PS4 pad buttons and the
 * sticks (lx, ly, rx, ry; 128 is centred) it holds now; 0 when it is off. */


/* Party death (always on in the port): sees what the game will
 * read from the pad (the give-up hold, attacks that revive a downed member) and, while the player
 * is down, lets go of all but Options and the camera stick. */

/* Kaniel 2026-10-25: the free camera (an opt-in setting, bbport.ini free_camera): the overlay says
 * every frame whether the setting allows it, its F7 toggles it, and the pad reader hands it the
 * pad after party death's (Square with L3 held toggles it; while it flies the game gets nothing). */




/* The mouse's motion (counts) while a co-op camera drives the view (spectating, the free camera):
 * 1 when it took it (the game's mouse camera turns nothing then). */


/* Party death's panel, for the overlay: the other party members playing it (online id, state,
 * HP, revive progress while down; `here` on this player's map), whom an attack would revive now
 * (an index into members, or -1) and this player's own down. */
enum { BBCOOP_VITAL_OFF, BBCOOP_VITAL_UP, BBCOOP_VITAL_DOWN, BBCOOP_VITAL_DEAD,
       BBCOOP_VITAL_SPECTATE /* Kaniel 2026-10-25: out of the fight, watching its teammates */ };
enum { BBCOOP_PANEL_MEMBERS = 4 };
typedef struct bbcoop_panel_member {
    char name[20]; /* "" when unknown */
    int vital;     /* BBCOOP_VITAL_* */
    int here;
    int32_t hp, hp_max;
    uint32_t landed, needed;
    uint32_t vials, bullets; /* Kaniel 2026-10-18: beside the name */
} bbcoop_panel_member;
typedef struct bbcoop_panel {
    int member_count;
    bbcoop_panel_member members[BBCOOP_PANEL_MEMBERS];
    int revive_target;
    int vital; /* this player's */
    uint32_t landed, needed;
    float give_up; /* the give-up hold, 0 to 1 */
    int native_list; /* the game's HUD shows the party list (the party HUD's CoopParty tags) */
    int native_prompt; /* the game's HUD shows the prompt (CoopPrompt): the overlay draws its glyph only */
    int native_supplies; /* the game's HUD shows the vials and bullets (CoopSupply): the overlay draws none */
    /* Kaniel 2026-10-25: while this player spectates (vital BBCOOP_VITAL_SPECTATE), the teammate
     * it watches (UTF-8; "" a Hunter of unknown name), `watching` 0 while nobody stands to watch. */
    int watching;
    char watching_name[40];
} bbcoop_panel;
/* Fills `panel`; 0 when there is nothing to draw (party death off, no party session, nobody else
 * on the vitals board and this player not down). */

/* Kaniel 2026-10-17: the teammate compass. The party members on this player's map as the camera
 * sees them: bearing in radians (0 ahead, positive to the right), distance in metres, `x` the
 * place on the strip (-1 its left end, 1 its right end; `pinned`: past the strip's span, at its
 * end) and `member` the index into the party panel's members (its colour). 0 when there is
 * nothing to draw: no party session, nobody here, the camera not found, the game's HUD not up (a
 * load, a cutscene). */
enum { BBCOOP_COMPASS_MARKERS = 4 };
typedef struct bbcoop_compass_marker {
    char name[20]; /* the panel's name, "" when unknown */
    int member;
    float bearing, distance, x;
    int pinned;
    /* Kaniel 2026-10-17: its board name (bbcoop_member_portrait's key), BBCOOP_VITAL_* and its
     * revive's progress (0 to 1) while down. Downed markers come last (drawn over the others). */
    char board[40];
    int vital;
    float revive;
} bbcoop_compass_marker;
/* Kaniel 2026-10-20: this player's own bloodstain on this map, placed as the markers (only its
 * own: Kaniel after v1.0.2). */
typedef struct bbcoop_compass_stain {
    float bearing, distance, x;
    int pinned;
} bbcoop_compass_stain;
typedef struct bbcoop_compass {
    float heading; /* the camera's, for the strip's ticks */
    int count;
    bbcoop_compass_marker markers[BBCOOP_COMPASS_MARKERS];
    int has_stain;
    bbcoop_compass_stain stain;
} bbcoop_compass;

/* Kaniel 2026-10-17: the map screen (an Elden Ring style map). What it shows as the game thread
 * read it last while `open` (the screen is up; the game is read only then): this player's map and
 * where it stands (the game's metres on that map: x east, y up, z north; the camera's heading as
 * the compass's), the party members (on this map: where they stand), every lamp (`lit` for this
 * character; names by the game's text ids: menu FMG 30, the area's item FMG 19) and what would
 * stop a trip now (BBCOOP_MAP_*: GO when nothing would). 0 before the first reading. */
enum { BBCOOP_MAP_LAMPS = 80, BBCOOP_MAP_MEMBERS = 4 };
enum { BBCOOP_MAP_GO, BBCOOP_MAP_NOT_LIT, BBCOOP_MAP_NOT_IN_WORLD, BBCOOP_MAP_DOWN, BBCOOP_MAP_BOSS,
       BBCOOP_MAP_TRAVELLING };
typedef struct bbcoop_map_lamp {
    int32_t warp_point;
    uint32_t map;
    float x, y, z;
    int lit;
    int32_t name_id;
} bbcoop_map_lamp;
typedef struct bbcoop_map_member {
    char name[20];  /* the panel's name */
    char board[40]; /* bbcoop_member_portrait's key */
    uint32_t map;   /* 0 when not known */
    int has_at;
    float x, y, z;
    int vital; /* BBCOOP_VITAL_* */
} bbcoop_map_member;
/* Kaniel 2026-10-20: this player's own bloodstain on its map (any map), with its echoes (only its
 * own: Kaniel after v1.0.2). */
typedef struct bbcoop_map_stain {
    uint32_t map;
    float x, y, z;
    int32_t echoes;
} bbcoop_map_stain;
typedef struct bbcoop_map {
    int in_world;
    uint32_t map;
    int32_t area_name_id;
    int has_me;
    float x, y, z;
    int has_heading;
    float heading;
    int block; /* BBCOOP_MAP_*, for a lit lamp */
    int member_count;
    bbcoop_map_member members[BBCOOP_MAP_MEMBERS];
    int lamp_count;
    bbcoop_map_lamp lamps[BBCOOP_MAP_LAMPS];
    /* Kaniel 2026-10-18: the areas whose main bosses are down (the map shows all of them). */
    int cleared_count;
    uint32_t cleared[24];
    int has_stain;
    bbcoop_map_stain stain;
} bbcoop_map;

/* Kaniel 2026-10-24: team pings. The pings shown (one per team member, 20 s each) as the game
 * thread read them last: the sender's character name ("" when unknown: Hunter), `own` this
 * player's, its spot (the game's metres on `map`), `enemy` 1 while it follows an enemy,
 * `from_map` placed on the world map. On this player's map (`here`): its distance, its bearing
 * from the camera (as the compass's markers: `strip_x` / `strip_pinned` its place on the strip)
 * and, while the game's HUD is up, where it shows on the screen (`screen_x`, `screen_y`: fractions
 * of the game's picture; `pinned` at its edge, `arrow` the way it lies, radians on the screen, 0
 * right). `has_heading`: the camera's heading is known (the compass strip's ticks). 0 when there
 * is none. */
enum { BBCOOP_PINGS = 4 };
typedef struct bbcoop_ping {
    char name[40];
    int own;
    uint32_t map;
    float x, y, z;
    int enemy, from_map;
    int here;
    float distance, bearing, strip_x;
    int strip_pinned;
    int on_screen;
    float screen_x, screen_y;
    int pinned;
    float arrow;
    float seconds_left;
} bbcoop_ping;
typedef struct bbcoop_pings {
    int has_heading;
    float heading;
    int count;
    bbcoop_ping pings[BBCOOP_PINGS];
} bbcoop_pings;

/* A ping where the camera aims (the locked-on enemy while locked on: it follows it), placed by the
 * game thread (the pad's touchpad double tap, the ping key). */

/* A ping on the map screen: the spot under its cursor on the atlas (`atlas_x`, `atlas_z`) is on
 * the area drawn there (`areas`: each area's picture on the atlas and its world's place there;
 * `shown` wins where two overlap), at height `y`. 1 when it was asked for (0: on no area). */
typedef struct bbcoop_ping_area {
    uint32_t map;
    float x0, x1, z0, z1, dx, dz;
} bbcoop_ping_area;

/* The Insert menu's Team pings: off, none is placed, shown or heard. */

/* A ping's words beside its marker: the name and its distance (`has_distance`), else the area it
 * is in (`area`, may be ""). */

/* Where a map ping's words go (screen pixels): under its mark at (`x`, `y`) of radius `r`, else
 * over, right or left of it, off the place names drawn there (`taken`: `count` boxes of x0, y0, x1,
 * y1); the words' box into `out` (x0, y0, x1, y1). */

/* A trip from the map to the lamp (a warp point of the view's lamps), started by the game thread
 * if nothing stops it. */

/* Kaniel 2026-10-18 (fog of war): the cells this character has walked on a map, BBCOOP_MAP_CELL
 * metres square, as (x, z) cell pairs into `xz` (2 * `max` values); returns how many. */
enum { BBCOOP_MAP_CELL = 8 };

/* An area's name id (item FMG 19) by its packed map. */

/* The map screen opens (1 from the game's System menu, 2 from the port's Insert menu or its key)
 * and closes (0); opened from the System menu, its page closes with it (bbcoop_team_menu_back
 * presses Circle a moment later). bbcoop_map_screen: 1 while it is open. */


/* Kaniel 2026-10-24: how far the HUD's groups are moved toward the screen's edges on another aspect
 * ratio than 16:9 (BbGuestHooks::HudEdgeShift, the HUD stage's pixels): the native party list
 * follows the player's bars. Any thread. */

/* Kaniel 2026-10-18: the pad's touchpad held: the map opens (as from the Insert menu) while the
 * player is in the world. */

/* A member's portrait by its board name: round, BBCOOP_PORTRAIT_SIDE square RGBA into `rgba`
 * (`size` bytes). Its id (changes with the picture, 0 none) into `id`; 1 when it has one. */
enum { BBCOOP_PORTRAIT_SIDE = 128 };

/* A revive's progress, 0 to 1: the share of the damage it needs that has landed (`landed`
 * and `needed` from the panel). */

/* Where a file of the player's game folder (app0) is on this PC, `relative` like
 * "dvdroot_ps4/menu/common.tpf.dcx"; 0 before the game is installed or when `out` is too small. */


/* Party portraits (the co-op code's bloodborne_portrait.h). The texture cache read back the status
 * page's model (its render target, `width` x `height` RGBA rows): this character's portrait once
 * the page closes. */

/* The party list's portrait slot `slot` (0-2, the party HUD's CoopPartyFace): its version, which
 * changes whenever its picture does; with the picture (64x64 RGBA into `rgba`, `size` bytes) 1, 0
 * when it shows none. */

/* The off-screen status model is drawn (TickPortraits): read the 560x768 model target back as it
 * is drawn into, not only when the status page samples it. */



/* The game opens a file (its guest path): the party code notes the character's save slot. */


/* The game unlocked a trophy itself; party members get it too. */


/* The map this game is on (packed, as the co-op log prints it; 0: none yet), for the port's
 * diagnostics lines. Reads the game's memory: not every frame. */


/* Phase 5, the team lobby (always on with co-op), for the game's own menu
 * (the team screen, bbport_overlay.cpp). Names are UTF-8; `id` is what a request names (a
 * player's lobby member, a team's id). */
enum { BBCOOP_LOBBY_TEAM = 5, /* Amanises 2026-10-29: teams of five (was 4) */ BBCOOP_LOBBY_PLAYERS = 16, BBCOOP_LOBBY_INVITES = 8,
       BBCOOP_LOBBY_WORLDS = 16, BBCOOP_LOBBY_FRIENDS = 32, BBCOOP_LOBBY_REQUESTS = 8,
       BBCOOP_LOBBY_SEARCH = 20, BBCOOP_LOBBY_OPEN = 12, BBCOOP_LOBBY_ASKS = 8 };
enum { BBCOOP_LOBBY_OFFLINE, BBCOOP_LOBBY_TITLE, BBCOOP_LOBBY_PLAYING };
/* Amanises 2026-10-25: what a listed player is to this one (LobbyPlayer.Relation). */
enum { BBCOOP_FRIEND_NONE, BBCOOP_FRIEND_YES, BBCOOP_FRIEND_SENT, BBCOOP_FRIEND_RECEIVED,
       BBCOOP_FRIEND_SELF };
typedef struct bbcoop_lobby_entry {
    char name[40];
    char id[40];
    int state;    /* BBCOOP_LOBBY_*: a player's or a member's */
    int ready;    /* a member's */
    int relation; /* BBCOOP_FRIEND_*: a player's, a friend's, a search result's */
    int in_my_team; /* a player's, a friend's or a search result's: in this player's team already */
    /* Amanises 2026-10-26: a player's, a friend's or a search result's team (empty name, 0 in
     * none): its leader's name, its size, open to anyone, its hunt begun. */
    char team_leader[40];
    int team_members;
    int team_open;
    int team_started;
} bbcoop_lobby_entry;
/* Amanises 2026-10-25: an open team as a player in no team sees it (`id` its team, `name` its
 * leader's). */
typedef struct bbcoop_lobby_open {
    char name[40];
    char id[40];
    int members;
    int started; /* its hunt is on */
    int asked;   /* this player asked to join it */
    int open;    /* anyone joins at once (else its leader takes the ones who ask) */
} bbcoop_lobby_open;
/* Kaniel 2026-10-17: one of the server's worlds (each kept apart on the server; any team plays
 * any of them). */
typedef struct bbcoop_lobby_world {
    char id[40];
    char name[64]; /* "Kaniel's world" */
    char when[32]; /* when it was last played, local time ("16 Oct 19:12"), "" when not known */
    int lamps;     /* its lamps lit (how far it is) */
    /* Kaniel 2026-10-17 (the list as the game's Load Game): when it was made ("14 Oct 2026", ""
     * when not known), the characters that played in it ("Kaniel, Ada"), and 1 while another team
     * plays it (it cannot be picked then). */
    char created[32];
    char characters[160];
    int busy;
} bbcoop_lobby_world;
typedef struct bbcoop_lobby {
    int signed_in; /* the server answered */
    int in_team, leader, started;
    int member_count, player_count, invite_count;
    bbcoop_lobby_entry members[BBCOOP_LOBBY_TEAM];       /* the leader first */
    bbcoop_lobby_entry players[BBCOOP_LOBBY_PLAYERS];    /* others signed in, not in this team */
    bbcoop_lobby_entry invites[BBCOOP_LOBBY_INVITES];    /* name: who invited, id: the team */
    char notice[96];                                      /* the server's last refusal */
    char me[40];                                          /* this player's id */
    /* Kaniel 2026-10-16: the screen opened from the game's System menu (not the title's load),
     * a save playing, and playing in the team's world. */
    int menu, playing, in_hunt;
    /* Kaniel 2026-10-17: the server's worlds, the last played first, and the one the team's next
     * Start plays (before a team: the one its team will take): an index into them, -1 a new
     * world. */
    int world_count, world;
    bbcoop_lobby_world worlds[BBCOOP_LOBBY_WORLDS];
    /* The team's code ("K7M 2QX"), for its leader to hand out to a friend the lobby does not list
     * (a hosted server lists 32 players); "" for the others. */
    char code[16];
    /* Invasions (docs/INVASIONS.md): the team's leader allows invaders into its world. */
    int allow_invaders;
    /* Kaniel 2026-10-25: the host rules, the team's (its leader's launcher's); before a team,
     * this player's own launcher's. */
    int rule_rot, rule_travel, rule_vote, rule_scale;
    /* Kaniel 2026-10-28: the boss tempo (0 Vanilla, 1 Aggressive, 2 Relentless). */
    int rule_tempo;
    /* Kaniel 2026-11-11: friendly fire (the teammates' strikes land on each other). */
    int rule_friendly_fire;
    /* Kaniel 2026-11-05: the enemies' strength, the team's: HP, damage and poise multipliers (a
     * full team's with rule_scale, Auto; everyone's without, Fixed). */
    float rule_hp, rule_damage, rule_poise;
    /* Kaniel 2026-10-25: the team's death mode, the leader's pick (BBCOOP_DEATH_*). */
    int death_mode;
    /* Amanises 2026-10-25: friends (online first), the friend requests waiting for an answer, the
     * ones sent, and the last player search (its text and what it found, online or not). */
    int friend_count, request_count, sent_count, search_count;
    bbcoop_lobby_entry friends[BBCOOP_LOBBY_FRIENDS];
    bbcoop_lobby_entry requests[BBCOOP_LOBBY_REQUESTS];
    bbcoop_lobby_entry sent[BBCOOP_LOBBY_REQUESTS];
    bbcoop_lobby_entry search[BBCOOP_LOBBY_SEARCH];
    char search_query[40];
    /* Amanises 2026-10-25, open teams: the most a team holds (the server's), the leader's team
     * listed to all, the open teams (to a player in no team), who asked to join (to a leader). */
    int team_size;
    int join; /* BBCOOP_JOIN_*: how the team is joined (its leader says) */
    /* Kaniel 2026-11-01: a public server (quick match is offered), and this player's team came
     * from quick match and waits for hunters. */
    int quick_match, quick_waiting;
    int open_count, ask_count;
    bbcoop_lobby_open open_teams[BBCOOP_LOBBY_OPEN];
    bbcoop_lobby_entry asks[BBCOOP_LOBBY_ASKS];
    char team[40]; /* Amanises 2026-10-25: the team's id ("" in no team), its Discord party */
} bbcoop_lobby;
enum { BBCOOP_DEATH_DOWN = 0, BBCOOP_DEATH_SPECTATE = 1 };
/* Fills `lobby`; 0 when the team lobby is off. */

/* Players' reports (Discord, 1.0.0 to 1.3.x): with the co-op server out of reach the game said
 * "not signed in to PlayStation Network". Why this game's sign-in to the co-op server failed
 * (BBCOOP_SIGN_IN_*; 0 while it is signed in, still signing in, or plays offline), with the
 * server's address as the launcher gave it ("26.1.2.3:31313") and, for REFUSED, the server's own
 * line (the build check on join). The game's dialog and the team screen say it. */
enum {
    BBCOOP_SIGN_IN_OK = 0,
    BBCOOP_SIGN_IN_NO_ANSWER = 1,   /* nothing answers there: not started, a firewall, the address */
    BBCOOP_SIGN_IN_WRONG_LOGIN = 2, /* the server refused the login or its password */
    BBCOOP_SIGN_IN_OTHER = 3,
    BBCOOP_SIGN_IN_REFUSED = 4,     /* the server refused this game: `reason` */
    BBCOOP_SIGN_IN_CONNECTING = 5,  /* background connect / live server switch in progress */
};

/* 1 for the game's own "not signed in to PlayStation Network" texts (its message category and
 * id): the ones the port's lookup hook answers with the co-op server's reason. */

/* Kaniel 2026-10-25, the Rot host rule: this player's rot for the party HUD, each penalty's kind
 * (BBCOOP_ROT_*), the oldest first; 0 while the rule is off or there is none. */
enum {
    BBCOOP_ROT_MAX = 5,
    BBCOOP_ROT_MAX_HP = 1,
    BBCOOP_ROT_MAX_STAMINA = 2,
    BBCOOP_ROT_STAMINA_USE = 3,
    BBCOOP_ROT_RALLY = 4,
    BBCOOP_ROT_DISCOVERY = 5
};
typedef struct bbcoop_rot {
    int count;
    int kinds[BBCOOP_ROT_MAX];
} bbcoop_rot;

/* Kaniel 2026-10-25, the travel together host rule: the question over the game. `question` 1:
 * this player's trip, with the team or alone; 2: `from`'s trip for the team (the vote), Yes or
 * No within `seconds_left`. `waiting`: this player's trip waits for the team's vote. `point` the
 * trip's warp point, `lamp_name_id` its lamp's name (item FMG; -1 none). `notice` 1: `from` said
 * No to this player's trip; 2: `from`'s trip is off. 0 when there is nothing to show. */
typedef struct bbcoop_team_travel {
    int question;
    int32_t point;
    int32_t lamp_name_id;
    char from[40];
    float seconds_left;
    int waiting;
    int notice;
} bbcoop_team_travel;

/* The answer to the question shown: 1 Yes (with the team), 0 No (alone). */

/* The menu's requests (TeamRequest actions): create, leave, invite a player (`id`), accept or
 * decline an invite (`id`: its team), remove a member (`id`). */
enum { BBCOOP_TEAM_CREATE = 1, BBCOOP_TEAM_INVITE = 2, BBCOOP_TEAM_ACCEPT = 3,
       BBCOOP_TEAM_DECLINE = 4, BBCOOP_TEAM_LEAVE = 5, BBCOOP_TEAM_REMOVE = 6,
       BBCOOP_TEAM_WORLD = 10 /* the leader picks the world (`id`; "" a new one) */,
       BBCOOP_TEAM_FORGET_WORLD = 11 /* the leader forgets a world (`id`) */,
       BBCOOP_TEAM_JOIN_CODE = 12 /* join the team of a typed code (`id`) */,
       BBCOOP_TEAM_NEW_CODE = 13 /* the leader: a fresh code, the old one joins no more */,
       BBCOOP_TEAM_INVITE_NAME = 14 /* invite the player of a typed name (`id`) */,
       BBCOOP_TEAM_DEATH_MODE = 18 /* the leader picks the team's death mode (`id`: "0" or "1") */,
       /* Amanises 2026-10-25, friends: `id` a player's id; SEARCH's `id` is the text to find
        * ("" clears the results). */
       BBCOOP_TEAM_FRIEND_ADD = 19 /* ask, or accept its request */,
       BBCOOP_TEAM_FRIEND_REMOVE = 20 /* unfriend, or take a sent request back */,
       BBCOOP_TEAM_FRIEND_DECLINE = 21, BBCOOP_TEAM_SEARCH = 22,

       /* Amanises 2026-10-25, open teams: OPEN's `id` is a BBCOOP_JOIN_* ("0" invite only,
        * "1" ask, "2" open); ASK_JOIN (an open team: joins it) and ASK_CANCEL name a team,
        * ASK_ACCEPT and ASK_DECLINE the one who asked. */
       BBCOOP_TEAM_OPEN = 23, BBCOOP_TEAM_ASK_JOIN = 24, BBCOOP_TEAM_ASK_CANCEL = 25,
       BBCOOP_TEAM_ASK_ACCEPT = 26, BBCOOP_TEAM_ASK_DECLINE = 27,
       /* Amanises 2026-10-25: join the open team nearest this character's level, or make one */
       BBCOOP_TEAM_QUICK_MATCH = 29,
       /* Provi 2026-10-29: the leader puts out every lamp of a world (`id`) not played now. */
       BBCOOP_TEAM_RESET_LAMPS = 28,
       /* Kaniel 2026-11-05: the leader sets the team's rules on the team screen; `id` is
        * "rot,travel,vote,scale,tempo,hp,damage,poise" (ScreenRulesText), and ",1" after
        * them with friendly fire. */
       BBCOOP_TEAM_RULES = 16,
       /* Local client actions for Title-Screen Multiplayer direct launch. */
       BBCOOP_TEAM_TITLE_READY = 100,
       BBCOOP_TEAM_TITLE_UNREADY = 101,
       BBCOOP_TEAM_TITLE_LAUNCH = 102,
       BBCOOP_TEAM_SWITCH_SERVER = 103,
       BBCOOP_TEAM_REFRESH = 104 };
enum { BBCOOP_JOIN_INVITE_ONLY = 0, BBCOOP_JOIN_ASK = 1, BBCOOP_JOIN_OPEN = 2,
       BBCOOP_JOIN_FRIENDS = 3 };

/* Amanises 2026-10-25, Discord parties: friends who pressed Ask to Join on this player's Discord
 * status (`name`, `id` their Discord user), at most `most`; the answer sends them Discord's
 * invite (accept 1) or closes the request. */


/* The title holds a save's load for the team: the team screen is up (bbport_overlay.cpp). */

/* Invasions (docs/INVASIONS.md; the server's Invasions setting, off by default): a player in no
 * team asks to invade a team's world (1) or leaves the search or the invasion (0); a team's leader
 * allows invaders into its world (1) or not (0). The notice as the overlay shows it: 0 when there
 * is nothing to show. */
enum { BBCOOP_INVASION_NONE, BBCOOP_INVASION_TARGET, BBCOOP_INVASION_INVADER };
enum { BBCOOP_INVASION_SEARCHING = 1, BBCOOP_INVASION_APPROACHING, BBCOOP_INVASION_ACTIVE,
       BBCOOP_INVASION_RETURNING, BBCOOP_INVASION_ENDED };
/* How it ended (bbcoop::InvasionEnd::Reason). */
enum { BBCOOP_INVASION_INVADER_DIED = 1, BBCOOP_INVASION_TARGET_KILLED = 2,
       BBCOOP_INVASION_PARTY_WIPED = 3, BBCOOP_INVASION_NOT_FOUND = 9,
       BBCOOP_INVASION_REFUSED = 10 };
typedef struct bbcoop_invasion {
    int role;    /* BBCOOP_INVASION_TARGET (this team's world) or _INVADER */
    int phase;   /* BBCOOP_INVASION_SEARCHING .. _ENDED */
    int seconds; /* the countdown while approaching */
    int reason;  /* once ended */
    char name[40]; /* the other side: the invader's name, or the hunted host's */
} bbcoop_invasion;



/* Kaniel 2026-10-16: the team menu in game. The System menu's "Co-op Team" page opens the team
 * screen over the game (1) and its buttons close it (0); a moment after it closed the pad presses
 * Circle for the game (1 while held) so the page under it closes too. The port's Insert menu opens
 * it with 2: no page of the game under it, no Circle. "Join the hunt": this save
 * into its team's world where it stands (`team`: an invitation accepted first, or "" in a team). */


/* Kaniel 2026-10-17: the rig's team-worlds verb asks the team screen to open its world list: 1
 * once. */


/* Kaniel 2026-10-14: the team loading screen (League of Legends): each hunter's stage and bar,
 * up from the team's Start until every member is in the team's session. 0 when it is not up. */
enum { BBCOOP_LOAD_WAITING, BBCOOP_LOAD_LOADING, BBCOOP_LOAD_JOINING, BBCOOP_LOAD_READY };
typedef struct bbcoop_team_load_row {
    char name[40];
    int stage; /* BBCOOP_LOAD_* */
    int percent;
    int self;
} bbcoop_team_load_row;
typedef struct bbcoop_team_load {
    int count;
    bbcoop_team_load_row rows[BBCOOP_LOBBY_TEAM];
} bbcoop_team_load;

/* Kaniel 2026-10-15: while that screen is up the game's sound is held (runtime_audio.c reads this
 * every buffer): 1 held. */

/* And a cutscene under it is skipped: 1 while Options is to be held down for the game's skip
 * (runtime_pad.c, even while the screen takes the pad). */

/* Kaniel 2026-10-17: under a cutscene every party member on the map sees, Options is a vote
 * (runtime_pad.c, `options`: the player holds it): 0 the player's own, 1 held back (others still
 * watch), 2 pressed for the game's skip (everyone watching voted). */

/* The vote as the overlay shows it: 1 while some of those watching want to skip. */

/* Its buttons: the leader's start (a member is ready by itself, Kaniel 2026-10-20), or, in no
 * team, this save plays alone, or cancel back to the Title Menu. */
enum { BBCOOP_TEAM_GO_START = 1, BBCOOP_TEAM_GO_ALONE = 2, BBCOOP_TEAM_GO_CANCEL = 3 };


/* Kaniel 2026-10-25: team duels (the co-op code's bloodborne_duel.h). The team screen proposes one
 * (to the members on this map) or ends the one this player is in; the asked members answer a yes/no
 * box in the world; the overlay shows the countdown. Any thread. */
enum { BBCOOP_DUEL_NONE, BBCOOP_DUEL_ASKED, BBCOOP_DUEL_ANSWERED, BBCOOP_DUEL_COUNTDOWN,
       BBCOOP_DUEL_FIGHTING, BBCOOP_DUEL_OUT };
typedef struct bbcoop_duel {
    int part;           /* this player's: BBCOOP_DUEL_* */
    int may_propose;    /* someone else of the party is on this map and no duel is under way */
    int may_cancel;     /* this player is in the duel under way */
    float seconds_left; /* the question's or the countdown's */
    int fighters;       /* duelists still standing */
    /* Kaniel 2026-10-25: the countdown as shown: up, its number (3, 2, 1), the bar's fill (0 to 1)
     * and the fight's start once it is over. */
    int countdown_shown, countdown_number, countdown_fight;
    float countdown_fill;
    /* Amanises 2026-10-29: a teams' duel, and this player's team in it (BBCOOP_DUEL_TEAM_*; 0 none). */
    int teams, team;
} bbcoop_duel;


/* Amanises 2026-10-29: teams' duels. The teams, the hunters a duel goes to now (this player first,
 * then the party's others on its map), a duel proposed with each one's team (0: left out), and a
 * teams' question as the asked player reads it. */
enum { BBCOOP_DUEL_TEAM_YHARNAMITES = 1, BBCOOP_DUEL_TEAM_HUNTERS = 2, BBCOOP_DUEL_TEAM_GREAT_ONES = 3 };
#define BBCOOP_DUEL_CANDIDATES 8
typedef struct bbcoop_duel_candidate {
    char member[96]; /* board name */
    char name[64];   /* character name */
    int self;
} bbcoop_duel_candidate;


/* The names on each team (1-3 at [0]-[2], comma-separated) and this player's team; 0 when the
 * question is not a teams' duel. */


/* The duel waiting for this player's answer and who proposed it (a character name); 0 when none. */



/* The next thing to say once: its kind and whose name goes in; 0 when none. */
enum { BBCOOP_DUEL_NOTICE_BUSY, BBCOOP_DUEL_NOTICE_ALONE, BBCOOP_DUEL_NOTICE_DECLINED,
       BBCOOP_DUEL_NOTICE_CANCELLED, BBCOOP_DUEL_NOTICE_LEFT, BBCOOP_DUEL_NOTICE_MOVED,
       BBCOOP_DUEL_NOTICE_ONE_TEAM, BBCOOP_DUEL_NOTICE_TEAM_WON };


/* Trading between party members (the co-op code's bloodborne_trade.h, with
 * always on in the port with the server world): what the port's trade menus (shim/bbport_trade_menu.cpp) need. An
 * item is a kind (1 Blood Echoes with id 0, 2 goods by EquipParamGoods id, 3 an item of its own:
 * a weapon, armor, gem or rune by its full item id, category | id); texts are UTF-8 and `size`
 * bytes at most. Calls from the game's thread. */

/* Whether the item may be given (Kaniel 2026-10-15: any item; not the bell items). */


/* The quantity picker's line for giving the item to the nearest member on this map; 0 when
 * nobody is there to give to. */

/* The Blood Echoes picker's steps for what the player holds now: Up/Down (also its first and
 * lowest number) and the game's other step. */

/* Offers `count` of the item to the nearest member (taken out at once; an item of its own: the
 * inventory entry with `handle`, else the first): 1 when sent. */

/* Kaniel 2026-10-16: the giver picks who gets it. The members a trade may go to now (on this map,
 * standing, the nearest first): their count, and member `index`'s id (board name) and name; the
 * question and the offer for one of them (`member`: its id). */




/* The oldest offer to this player waiting for an answer: its id and question; 0 when none. */

/* Whether offer `id` still waits for this player's answer. */

/* Accepting takes what was asked for out first: 1 when it was a yes that went. */

/* The next notice to show, skipping those with nothing to say; 0 when none. */

/* Kaniel 2026-10-16 (the save editor's Give): items of the player's own (weapons, armor, gems,
 * runes: full item id, `count` of them) put in as a pickup does, with the game's popup (the
 * game's thread). 0 when trading's game functions are not known. */

/* The menus' tick: the co-op code runs it on the game's thread with its trades. */

/* Kaniel 2026-11-04 (cheat watch): the save editor changed the character (a dev build's); the
 * co-op server hears how many times this run in the character sheet. */

/* Items' names for the boxes (the save editor's, from the game's text): by full item id (goods
 * 0x40000000 | id), 1 when it knows the item. */

typedef struct BbCoopApi {
    uint32_t abi;
    uint32_t size;
    void (*note_segment)(uint64_t address, uint64_t size, unsigned flags);
    void (*install)(unsigned char *image, uint64_t eboot_size, void *code, uint64_t code_size, const char *app0);
    void (*crash_report)(void *exception_pointers);
    void (*window_closing)(void);
    int (*autoplay_pad)(uint32_t *buttons, uint8_t sticks[4]);
    void (*party_death_pad)(uint32_t *buttons, uint8_t sticks[4], uint8_t *l2, uint8_t *r2);
    void (*set_free_camera)(int allowed);
    void (*free_camera_toggle)(void);
    int (*free_camera_on)(void);
    void (*free_camera_pad)(uint32_t *buttons, uint8_t sticks[4], uint8_t *l2, uint8_t *r2);
    int (*camera_mouse)(float dx, float dy);
    int (*party_panel)(bbcoop_panel *panel);
    int (*compass_view)(bbcoop_compass *compass);
    int (*map_view)(bbcoop_map *map, int open);
    int (*pings_view)(bbcoop_pings *pings);
    void (*ping_aim)(void);
    int (*ping_map)(const bbcoop_ping_area *areas, int count, uint32_t shown, float atlas_x, float atlas_z, float y);
    void (*set_team_pings)(int on);
    void (*ping_label)(const char *name, int has_distance, float distance, const char *area, char *out, size_t size);
    void (*ping_label_place)(float x, float y, float r, float width, float height, const float *taken, int count, float gap, float out[4]);
    void (*map_travel)(int32_t warp_point);
    int (*map_explored)(uint32_t map, int16_t *xz, int max);
    int32_t (*map_area_name_id)(uint32_t map);
    void (*map_menu)(int open);
    int (*map_screen)(void);
    void (*set_hud_shift)(float dx, float dy);
    void (*map_from_pad)(void);
    int (*member_portrait)(const char *member, uint8_t *rgba, size_t size, uint32_t *id);
    float (*revive_share)(uint32_t landed, uint32_t needed);
    int (*game_file)(const char *relative, char *out, size_t size);
    void (*portrait_model)(const uint8_t *rgba, int width, int height);
    uint32_t (*portrait_version)(int slot);
    int (*portrait_offscreen_wanted)(void);
    int (*portrait_slot)(int slot, uint8_t *rgba, size_t size, uint32_t *version);
    void (*file_opened)(const char *guest_path);
    void (*trophy_unlocked)(int32_t trophy_id);
    uint32_t (*current_map)(void);
    int (*lobby_view)(bbcoop_lobby *lobby);
    int (*sign_in_problem)(char *server, size_t server_size, char *reason, size_t reason_size);
    int (*is_psn_sign_in_text)(uint32_t category, uint32_t id);
    int (*rot_view)(bbcoop_rot *rot);
    int (*team_travel_view)(bbcoop_team_travel *travel);
    void (*team_travel_answer)(int yes);
    void (*lobby_request)(int action, const char *id);
    int (*discord_asks)(bbcoop_lobby_entry *out, int most);
    void (*discord_answer)(const char *id, int accept);
    int (*team_screen)(void);
    void (*invade)(int on);
    void (*team_allow_invaders)(int allow);
    int (*invasion_view)(bbcoop_invasion *view);
    void (*team_menu)(int open);
    int (*team_menu_back)(void);
    int (*team_world_list_asked)(void);
    void (*team_join_hunt)(const char *team);
    int (*team_load_view)(bbcoop_team_load *view);
    int (*sound_held)(void);
    int (*cutscene_skip)(void);
    int (*cutscene_vote_pad)(int options);
    int (*cutscene_vote)(int *want, int *watching);
    void (*team_choose)(int what);
    void (*duel_view)(bbcoop_duel *duel);
    void (*duel_propose)(void);
    int (*duel_candidates)(bbcoop_duel_candidate *out, int max);
    void (*duel_propose_teams)(const bbcoop_duel_candidate *hunters, const int *teams, int count);
    int (*duel_ask_teams)(uint32_t id, int *mine, char names[3][256]);
    void (*duel_cancel)(void);
    int (*duel_ask)(uint32_t *id, char *name, size_t size);
    int (*duel_ask_open)(uint32_t id);
    void (*duel_answer)(uint32_t id, int accept);
    int (*duel_notice)(int *kind, int *team, char *name, size_t size);
    int (*trade_on)(void);
    int (*trade_tradeable)(uint32_t kind, uint32_t id);
    uint32_t (*trade_held)(uint32_t kind, uint32_t id);
    int (*trade_give_question)(uint32_t kind, uint32_t id, char *text, size_t size);
    void (*trade_echoes_picker)(uint32_t *step, uint32_t *big_step);
    int (*trade_offer)(uint32_t kind, uint32_t id, uint32_t count, uint32_t handle);
    int (*trade_partner_count)(void);
    int (*trade_partner)(int index, char *member, size_t member_size, char *name, size_t name_size);
    int (*trade_give_question_to)(const char *member, uint32_t kind, uint32_t id, char *text, size_t size);
    int (*trade_offer_to)(const char *member, uint32_t kind, uint32_t id, uint32_t count, uint32_t handle);
    int (*trade_ask)(uint64_t *id, char *text, size_t size);
    int (*trade_ask_open)(uint64_t id);
    int (*trade_answer)(uint64_t id, int accept);
    int (*trade_notice)(char *text, size_t size);
    int (*give_own_item)(uint32_t item_id, uint32_t count);
    void (*trade_set_ui_tick)(void (*tick)(void));
    void (*note_save_edit)(void);
    void (*trade_set_namer)(int (*namer)(uint32_t item_id, char *text, size_t size));
    void (*on_wcm_step_active)(uint64_t wcm_ptr);
    int (*should_skip_entity_in_area)(int32_t entity_id);
} BbCoopApi;

typedef int (*BbCoopInitHostFn)(const BbCoopHost *host);
typedef const BbCoopApi *(*BbCoopGetApiFn)(void);

#ifdef BBCOOP_IMPLEMENTATION
void bbcoop_note_segment(uint64_t address, uint64_t size, unsigned flags);
void bbcoop_install(unsigned char *image, uint64_t eboot_size, void *code, uint64_t code_size, const char *app0);
void bbcoop_crash_report(void *exception_pointers);
void bbcoop_window_closing(void);
int bbcoop_autoplay_pad(uint32_t *buttons, uint8_t sticks[4]);
void bbcoop_party_death_pad(uint32_t *buttons, uint8_t sticks[4], uint8_t *l2, uint8_t *r2);
void bbcoop_set_free_camera(int allowed);
void bbcoop_free_camera_toggle(void);
int bbcoop_free_camera_on(void);
void bbcoop_free_camera_pad(uint32_t *buttons, uint8_t sticks[4], uint8_t *l2, uint8_t *r2);
int bbcoop_camera_mouse(float dx, float dy);
int bbcoop_party_panel(bbcoop_panel *panel);
int bbcoop_compass_view(bbcoop_compass *compass);
int bbcoop_map_view(bbcoop_map *map, int open);
int bbcoop_pings_view(bbcoop_pings *pings);
void bbcoop_ping_aim(void);
int bbcoop_ping_map(const bbcoop_ping_area *areas, int count, uint32_t shown, float atlas_x, float atlas_z, float y);
void bbcoop_set_team_pings(int on);
void bbcoop_ping_label(const char *name, int has_distance, float distance, const char *area, char *out, size_t size);
void bbcoop_ping_label_place(float x, float y, float r, float width, float height, const float *taken, int count, float gap, float out[4]);
void bbcoop_map_travel(int32_t warp_point);
int bbcoop_map_explored(uint32_t map, int16_t *xz, int max);
int32_t bbcoop_map_area_name_id(uint32_t map);
void bbcoop_map_menu(int open);
int bbcoop_map_screen(void);
void bbcoop_set_hud_shift(float dx, float dy);
void bbcoop_map_from_pad(void);
int bbcoop_member_portrait(const char *member, uint8_t *rgba, size_t size, uint32_t *id);
float bbcoop_revive_share(uint32_t landed, uint32_t needed);
int bbcoop_game_file(const char *relative, char *out, size_t size);
void bbcoop_portrait_model(const uint8_t *rgba, int width, int height);
uint32_t bbcoop_portrait_version(int slot);
int bbcoop_portrait_offscreen_wanted(void);
int bbcoop_portrait_slot(int slot, uint8_t *rgba, size_t size, uint32_t *version);
void bbcoop_file_opened(const char *guest_path);
void bbcoop_trophy_unlocked(int32_t trophy_id);
uint32_t bbcoop_current_map(void);
int bbcoop_lobby_view(bbcoop_lobby *lobby);
int bbcoop_sign_in_problem(char *server, size_t server_size, char *reason, size_t reason_size);
int bbcoop_is_psn_sign_in_text(uint32_t category, uint32_t id);
int bbcoop_rot_view(bbcoop_rot *rot);
int bbcoop_team_travel_view(bbcoop_team_travel *travel);
void bbcoop_team_travel_answer(int yes);
void bbcoop_lobby_request(int action, const char *id);
int bbcoop_discord_asks(bbcoop_lobby_entry *out, int most);
void bbcoop_discord_answer(const char *id, int accept);
int bbcoop_team_screen(void);
void bbcoop_invade(int on);
void bbcoop_team_allow_invaders(int allow);
int bbcoop_invasion_view(bbcoop_invasion *view);
void bbcoop_team_menu(int open);
int bbcoop_team_menu_back(void);
int bbcoop_team_world_list_asked(void);
void bbcoop_team_join_hunt(const char *team);
int bbcoop_team_load_view(bbcoop_team_load *view);
int bbcoop_sound_held(void);
int bbcoop_cutscene_skip(void);
int bbcoop_cutscene_vote_pad(int options);
int bbcoop_cutscene_vote(int *want, int *watching);
void bbcoop_team_choose(int what);
void bbcoop_duel_view(bbcoop_duel *duel);
void bbcoop_duel_propose(void);
int bbcoop_duel_candidates(bbcoop_duel_candidate *out, int max);
void bbcoop_duel_propose_teams(const bbcoop_duel_candidate *hunters, const int *teams, int count);
int bbcoop_duel_ask_teams(uint32_t id, int *mine, char names[3][256]);
void bbcoop_duel_cancel(void);
int bbcoop_duel_ask(uint32_t *id, char *name, size_t size);
int bbcoop_duel_ask_open(uint32_t id);
void bbcoop_duel_answer(uint32_t id, int accept);
int bbcoop_duel_notice(int *kind, int *team, char *name, size_t size);
int bbcoop_trade_on(void);
int bbcoop_trade_tradeable(uint32_t kind, uint32_t id);
uint32_t bbcoop_trade_held(uint32_t kind, uint32_t id);
int bbcoop_trade_give_question(uint32_t kind, uint32_t id, char *text, size_t size);
void bbcoop_trade_echoes_picker(uint32_t *step, uint32_t *big_step);
int bbcoop_trade_offer(uint32_t kind, uint32_t id, uint32_t count, uint32_t handle);
int bbcoop_trade_partner_count(void);
int bbcoop_trade_partner(int index, char *member, size_t member_size, char *name, size_t name_size);
int bbcoop_trade_give_question_to(const char *member, uint32_t kind, uint32_t id, char *text, size_t size);
int bbcoop_trade_offer_to(const char *member, uint32_t kind, uint32_t id, uint32_t count, uint32_t handle);
int bbcoop_trade_ask(uint64_t *id, char *text, size_t size);
int bbcoop_trade_ask_open(uint64_t id);
int bbcoop_trade_answer(uint64_t id, int accept);
int bbcoop_trade_notice(char *text, size_t size);
int bbcoop_give_own_item(uint32_t item_id, uint32_t count);
void bbcoop_trade_set_ui_tick(void (*tick)(void));
void bbcoop_note_save_edit(void);
void bbcoop_trade_set_namer(int (*namer)(uint32_t item_id, char *text, size_t size));
void bbcoop_on_wcm_step_active(uint64_t wcm_ptr);
int bbcoop_should_skip_entity_in_area(int32_t entity_id);
#else
#ifdef BBCOOP_IN_GPU
const BbCoopApi *bbgpu_coop_api(void);
static inline const BbCoopApi *bbcoop_current_api(void) { return bbgpu_coop_api(); }
#else
const BbCoopApi *runtime_coop_api(void);
static inline const BbCoopApi *bbcoop_current_api(void) { return runtime_coop_api(); }
#endif
static inline int bbcoop_active(void) { return bbcoop_current_api() != NULL; }
static inline void bbcoop_note_segment(uint64_t address, uint64_t size, unsigned flags) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->note_segment) _api->note_segment(address, size, flags);
}
static inline void bbcoop_install(unsigned char *image, uint64_t eboot_size, void *code, uint64_t code_size, const char *app0) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->install) _api->install(image, eboot_size, code, code_size, app0);
}
static inline void bbcoop_crash_report(void *exception_pointers) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->crash_report) _api->crash_report(exception_pointers);
}
static inline void bbcoop_window_closing(void) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->window_closing) _api->window_closing();
}
static inline int bbcoop_autoplay_pad(uint32_t *buttons, uint8_t sticks[4]) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->autoplay_pad) ? _api->autoplay_pad(buttons, sticks) : 0;
}
static inline void bbcoop_party_death_pad(uint32_t *buttons, uint8_t sticks[4], uint8_t *l2, uint8_t *r2) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->party_death_pad) _api->party_death_pad(buttons, sticks, l2, r2);
}
static inline void bbcoop_set_free_camera(int allowed) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->set_free_camera) _api->set_free_camera(allowed);
}
static inline void bbcoop_free_camera_toggle(void) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->free_camera_toggle) _api->free_camera_toggle();
}
static inline int bbcoop_free_camera_on(void) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->free_camera_on) ? _api->free_camera_on() : 0;
}
static inline void bbcoop_free_camera_pad(uint32_t *buttons, uint8_t sticks[4], uint8_t *l2, uint8_t *r2) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->free_camera_pad) _api->free_camera_pad(buttons, sticks, l2, r2);
}
static inline int bbcoop_camera_mouse(float dx, float dy) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->camera_mouse) ? _api->camera_mouse(dx, dy) : 0;
}
static inline int bbcoop_party_panel(bbcoop_panel *panel) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->party_panel) ? _api->party_panel(panel) : 0;
}
static inline int bbcoop_compass_view(bbcoop_compass *compass) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->compass_view) ? _api->compass_view(compass) : 0;
}
static inline int bbcoop_map_view(bbcoop_map *map, int open) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->map_view) ? _api->map_view(map, open) : 0;
}
static inline int bbcoop_pings_view(bbcoop_pings *pings) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->pings_view) ? _api->pings_view(pings) : 0;
}
static inline void bbcoop_ping_aim(void) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->ping_aim) _api->ping_aim();
}
static inline int bbcoop_ping_map(const bbcoop_ping_area *areas, int count, uint32_t shown, float atlas_x, float atlas_z, float y) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->ping_map) ? _api->ping_map(areas, count, shown, atlas_x, atlas_z, y) : 0;
}
static inline void bbcoop_set_team_pings(int on) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->set_team_pings) _api->set_team_pings(on);
}
static inline void bbcoop_ping_label(const char *name, int has_distance, float distance, const char *area, char *out, size_t size) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->ping_label) _api->ping_label(name, has_distance, distance, area, out, size);
}
static inline void bbcoop_ping_label_place(float x, float y, float r, float width, float height, const float *taken, int count, float gap, float out[4]) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->ping_label_place) _api->ping_label_place(x, y, r, width, height, taken, count, gap, out);
}
static inline void bbcoop_map_travel(int32_t warp_point) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->map_travel) _api->map_travel(warp_point);
}
static inline int bbcoop_map_explored(uint32_t map, int16_t *xz, int max) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->map_explored) ? _api->map_explored(map, xz, max) : 0;
}
static inline int32_t bbcoop_map_area_name_id(uint32_t map) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->map_area_name_id) ? _api->map_area_name_id(map) : 0;
}
static inline void bbcoop_map_menu(int open) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->map_menu) _api->map_menu(open);
}
static inline int bbcoop_map_screen(void) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->map_screen) ? _api->map_screen() : 0;
}
static inline void bbcoop_set_hud_shift(float dx, float dy) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->set_hud_shift) _api->set_hud_shift(dx, dy);
}
static inline void bbcoop_map_from_pad(void) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->map_from_pad) _api->map_from_pad();
}
static inline int bbcoop_member_portrait(const char *member, uint8_t *rgba, size_t size, uint32_t *id) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->member_portrait) ? _api->member_portrait(member, rgba, size, id) : 0;
}
static inline float bbcoop_revive_share(uint32_t landed, uint32_t needed) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->revive_share) ? _api->revive_share(landed, needed) : 0.0f;
}
static inline int bbcoop_game_file(const char *relative, char *out, size_t size) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->game_file) ? _api->game_file(relative, out, size) : 0;
}
static inline void bbcoop_portrait_model(const uint8_t *rgba, int width, int height) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->portrait_model) _api->portrait_model(rgba, width, height);
}
static inline uint32_t bbcoop_portrait_version(int slot) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->portrait_version) ? _api->portrait_version(slot) : 0;
}
static inline int bbcoop_portrait_offscreen_wanted(void) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->portrait_offscreen_wanted) ? _api->portrait_offscreen_wanted() : 0;
}
static inline int bbcoop_portrait_slot(int slot, uint8_t *rgba, size_t size, uint32_t *version) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->portrait_slot) ? _api->portrait_slot(slot, rgba, size, version) : 0;
}
static inline void bbcoop_file_opened(const char *guest_path) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->file_opened) _api->file_opened(guest_path);
}
static inline void bbcoop_trophy_unlocked(int32_t trophy_id) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->trophy_unlocked) _api->trophy_unlocked(trophy_id);
}
static inline uint32_t bbcoop_current_map(void) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->current_map) ? _api->current_map() : 0;
}
static inline int bbcoop_lobby_view(bbcoop_lobby *lobby) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->lobby_view) ? _api->lobby_view(lobby) : 0;
}
static inline int bbcoop_sign_in_problem(char *server, size_t server_size, char *reason, size_t reason_size) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->sign_in_problem) ? _api->sign_in_problem(server, server_size, reason, reason_size) : 0;
}
static inline int bbcoop_is_psn_sign_in_text(uint32_t category, uint32_t id) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->is_psn_sign_in_text) ? _api->is_psn_sign_in_text(category, id) : 0;
}
static inline int bbcoop_rot_view(bbcoop_rot *rot) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->rot_view) ? _api->rot_view(rot) : 0;
}
static inline int bbcoop_team_travel_view(bbcoop_team_travel *travel) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->team_travel_view) ? _api->team_travel_view(travel) : 0;
}
static inline void bbcoop_team_travel_answer(int yes) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->team_travel_answer) _api->team_travel_answer(yes);
}
static inline void bbcoop_lobby_request(int action, const char *id) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->lobby_request) _api->lobby_request(action, id);
}
static inline int bbcoop_discord_asks(bbcoop_lobby_entry *out, int most) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->discord_asks) ? _api->discord_asks(out, most) : 0;
}
static inline void bbcoop_discord_answer(const char *id, int accept) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->discord_answer) _api->discord_answer(id, accept);
}
static inline int bbcoop_team_screen(void) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->team_screen) ? _api->team_screen() : 0;
}
static inline void bbcoop_invade(int on) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->invade) _api->invade(on);
}
static inline void bbcoop_team_allow_invaders(int allow) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->team_allow_invaders) _api->team_allow_invaders(allow);
}
static inline int bbcoop_invasion_view(bbcoop_invasion *view) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->invasion_view) ? _api->invasion_view(view) : 0;
}
static inline void bbcoop_team_menu(int open) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->team_menu) _api->team_menu(open);
}
static inline int bbcoop_team_menu_back(void) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->team_menu_back) ? _api->team_menu_back() : 0;
}
static inline int bbcoop_team_world_list_asked(void) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->team_world_list_asked) ? _api->team_world_list_asked() : 0;
}
static inline void bbcoop_team_join_hunt(const char *team) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->team_join_hunt) _api->team_join_hunt(team);
}
static inline int bbcoop_team_load_view(bbcoop_team_load *view) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->team_load_view) ? _api->team_load_view(view) : 0;
}
static inline int bbcoop_sound_held(void) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->sound_held) ? _api->sound_held() : 0;
}
static inline int bbcoop_cutscene_skip(void) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->cutscene_skip) ? _api->cutscene_skip() : 0;
}
static inline int bbcoop_cutscene_vote_pad(int options) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->cutscene_vote_pad) ? _api->cutscene_vote_pad(options) : 0;
}
static inline int bbcoop_cutscene_vote(int *want, int *watching) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->cutscene_vote) ? _api->cutscene_vote(want, watching) : 0;
}
static inline void bbcoop_team_choose(int what) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->team_choose) _api->team_choose(what);
}
static inline void bbcoop_duel_view(bbcoop_duel *duel) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->duel_view) _api->duel_view(duel);
}
static inline void bbcoop_duel_propose(void) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->duel_propose) _api->duel_propose();
}
static inline int bbcoop_duel_candidates(bbcoop_duel_candidate *out, int max) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->duel_candidates) ? _api->duel_candidates(out, max) : 0;
}
static inline void bbcoop_duel_propose_teams(const bbcoop_duel_candidate *hunters, const int *teams, int count) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->duel_propose_teams) _api->duel_propose_teams(hunters, teams, count);
}
static inline int bbcoop_duel_ask_teams(uint32_t id, int *mine, char names[3][256]) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->duel_ask_teams) ? _api->duel_ask_teams(id, mine, names) : 0;
}
static inline void bbcoop_duel_cancel(void) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->duel_cancel) _api->duel_cancel();
}
static inline int bbcoop_duel_ask(uint32_t *id, char *name, size_t size) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->duel_ask) ? _api->duel_ask(id, name, size) : 0;
}
static inline int bbcoop_duel_ask_open(uint32_t id) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->duel_ask_open) ? _api->duel_ask_open(id) : 0;
}
static inline void bbcoop_duel_answer(uint32_t id, int accept) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->duel_answer) _api->duel_answer(id, accept);
}
static inline int bbcoop_duel_notice(int *kind, int *team, char *name, size_t size) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->duel_notice) ? _api->duel_notice(kind, team, name, size) : 0;
}
static inline int bbcoop_trade_on(void) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->trade_on) ? _api->trade_on() : 0;
}
static inline int bbcoop_trade_tradeable(uint32_t kind, uint32_t id) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->trade_tradeable) ? _api->trade_tradeable(kind, id) : 0;
}
static inline uint32_t bbcoop_trade_held(uint32_t kind, uint32_t id) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->trade_held) ? _api->trade_held(kind, id) : 0;
}
static inline int bbcoop_trade_give_question(uint32_t kind, uint32_t id, char *text, size_t size) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->trade_give_question) ? _api->trade_give_question(kind, id, text, size) : 0;
}
static inline void bbcoop_trade_echoes_picker(uint32_t *step, uint32_t *big_step) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->trade_echoes_picker) _api->trade_echoes_picker(step, big_step);
}
static inline int bbcoop_trade_offer(uint32_t kind, uint32_t id, uint32_t count, uint32_t handle) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->trade_offer) ? _api->trade_offer(kind, id, count, handle) : 0;
}
static inline int bbcoop_trade_partner_count(void) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->trade_partner_count) ? _api->trade_partner_count() : 0;
}
static inline int bbcoop_trade_partner(int index, char *member, size_t member_size, char *name, size_t name_size) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->trade_partner) ? _api->trade_partner(index, member, member_size, name, name_size) : 0;
}
static inline int bbcoop_trade_give_question_to(const char *member, uint32_t kind, uint32_t id, char *text, size_t size) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->trade_give_question_to) ? _api->trade_give_question_to(member, kind, id, text, size) : 0;
}
static inline int bbcoop_trade_offer_to(const char *member, uint32_t kind, uint32_t id, uint32_t count, uint32_t handle) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->trade_offer_to) ? _api->trade_offer_to(member, kind, id, count, handle) : 0;
}
static inline int bbcoop_trade_ask(uint64_t *id, char *text, size_t size) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->trade_ask) ? _api->trade_ask(id, text, size) : 0;
}
static inline int bbcoop_trade_ask_open(uint64_t id) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->trade_ask_open) ? _api->trade_ask_open(id) : 0;
}
static inline int bbcoop_trade_answer(uint64_t id, int accept) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->trade_answer) ? _api->trade_answer(id, accept) : 0;
}
static inline int bbcoop_trade_notice(char *text, size_t size) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->trade_notice) ? _api->trade_notice(text, size) : 0;
}
static inline int bbcoop_give_own_item(uint32_t item_id, uint32_t count) {
    const BbCoopApi *_api = bbcoop_current_api();
    return (_api && _api->give_own_item) ? _api->give_own_item(item_id, count) : 0;
}
static inline void bbcoop_trade_set_ui_tick(void (*tick)(void)) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->trade_set_ui_tick) _api->trade_set_ui_tick(tick);
}
static inline void bbcoop_note_save_edit(void) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->note_save_edit) _api->note_save_edit();
}
static inline void bbcoop_trade_set_namer(int (*namer)(uint32_t item_id, char *text, size_t size)) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->trade_set_namer) _api->trade_set_namer(namer);
}
static inline void bbcoop_on_wcm_step_active(uint64_t wcm_ptr) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api && _api->size >= offsetof(BbCoopApi, on_wcm_step_active) + sizeof(_api->on_wcm_step_active) &&
        _api->on_wcm_step_active) {
        _api->on_wcm_step_active(wcm_ptr);
    }
}
static inline int bbcoop_should_skip_entity_in_area(int32_t entity_id) {
    const BbCoopApi *_api = bbcoop_current_api();
    if (_api &&
        _api->size >= offsetof(BbCoopApi, should_skip_entity_in_area) +
                          sizeof(_api->should_skip_entity_in_area) &&
        _api->should_skip_entity_in_area) {
        return _api->should_skip_entity_in_area(entity_id);
    }
    return 0;
}
#endif /* BBCOOP_IMPLEMENTATION */

#ifdef __cplusplus
}
#endif
#endif /* BBCOOP_API_H */
