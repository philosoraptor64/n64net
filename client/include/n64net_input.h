/* n64net input exchange: the input ledger, prediction, rollback trigger,
 * time sync, sync checks and away/back notices, for one online match.
 * Game-neutral C API (client/src/n64net_input.cpp).
 *
 * Model. A tick is one step of the game's simulation that reads controllers
 * once. Every machine owns one or more players (local_mask: up to 4 controllers
 * on one device); each local controller sample taken at tick t
 * is applied by every machine at tick t + input_delay. Remote inputs that
 * haven't arrived are predicted (the last confirmed input repeats). When a
 * remote input arrives for a tick that was already simulated with a wrong
 * prediction, the earliest such tick is reported as a rollback: the game
 * restores its state from before that tick and resimulates up to the present
 * (n64net_rollback_frame helps with that). rollback_window bounds how far the
 * game may run ahead of the confirmed inputs; 0 means lockstep (never
 * predict: wait for every input).
 *
 * The library does not own a socket: it calls config.send() with datagrams
 * for the other machine(s) and the game passes every received datagram to
 * n64net_input_handle_packet() (it returns 0 for datagrams that aren't its
 * own, magic 'N64I', so they can share a socket with the game's own packets
 * and with voice). Everything is called from the game thread.
 *
 * Per tick (rollback):
 *     n64net_rollback_frame(net, tick, &callbacks);   // performs a pending rollback, saves state
 *     n64net_input_set_local(net, tick, my_pad);       // sample; sent to the peer
 *     while (!n64net_input_ready(net, tick)) { receive packets; n64net_input_resend(net); wait }
 *     for each player p: n64net_input_get(net, p, tick, &pad)  -> run the tick
 *     n64net_sync_record(net, tick, kind, hash);       // now and then
 * and once per displayed frame, before the tick: if (n64net_timesync_should_skip(net)) skip
 * the game step this frame (re-present the last frame). */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define N64NET_INPUT_MAGIC 0x4E363449u /* 'N64I' */
#define N64NET_INPUT_MAX_PLAYERS 4
#define N64NET_INPUT_MAX_PACKET 1024 /* header/trailer + frames (events make frames bigger: the
                                         sender packs as many as fit) */
#define N64NET_INPUT_MAX_EVENT 16    /* bytes of one tick's event (n64net_input_set_event) */

typedef struct n64net_pad {
    uint16_t buttons;
    int8_t stick_x;
    int8_t stick_y;
    /* Extended input (added for Perfect Dark): the right stick and button bits 16-31 (ports that add
       buttons beyond the N64's 16). Games that leave them 0 keep the original 4-byte-per-frame
       packets, so older builds still understand them. */
    int8_t rstick_x;
    int8_t rstick_y;
    uint16_t buttons_hi;
} n64net_pad;

typedef struct n64net_input n64net_input;

typedef struct n64net_input_config {
    int num_players;           /* 2..N64NET_INPUT_MAX_PLAYERS, players 0..n-1 */
    int local_player;          /* the player this machine controls (with local_mask: its first one) */
    uint32_t remote_mask;      /* players driven by other machines (bit p); 0 = all not local.
                                  Players in neither (CPUs, empty slots) read as neutral input */
    uint32_t session_id;       /* equal on both machines; packets from other sessions are ignored */
    uint32_t start_tick;       /* first tick of the match (inputs before it are never needed) */
    uint32_t input_delay;      /* ticks between sampling and applying local input (>= 0) */
    uint32_t rollback_window;  /* max ticks simulated past the confirmed inputs; 0 = lockstep */
    uint32_t ticks_per_second; /* the game's tick rate (time sync pacing); default 60 */
    void (*send)(void *user, const uint8_t *data, uint32_t size);
    void *user;
    void (*log)(const char *fmt, ...);  /* optional */
    uint64_t (*now_usecs)(void);        /* optional monotonic clock (tests); default steady clock */
    uint32_t local_mask;       /* players this machine controls (bit p); 0 = just local_player.
                                  Must include local_player. Each local player's inputs travel in
                                  their own packets (the same format), so other machines need no
                                  notice of how players are spread over devices beyond remote_mask. */
    int joining;               /* 1: this machine joins a match already running (its players are retired
                                  there: CPUs or idle). Every tick up to the one its players go live at
                                  comes from the host's input log (see "Joining a running match") */
    void (*send_to)(void *user, int player, const uint8_t *data, uint32_t size);
                               /* optional: send to the machine of `player` only (the input log for a
                                  joiner is big); without it the log goes to every machine (others drop it) */
} n64net_input_config;

n64net_input *n64net_input_create(const n64net_input_config *config);
void n64net_input_destroy(n64net_input *net);

/* The local controller sampled at `tick` (call once per tick, before
 * n64net_input_get for that tick; never during a resimulation). It is applied
 * at tick + input_delay. The first input_delay ticks after start_tick are
 * neutral (sent from the start, so lockstep can't deadlock on them); with a
 * delay of 0, lockstep needs each side to sample before waiting. Sends an
 * input packet. */
void n64net_input_set_local(n64net_input *net, uint32_t tick, n64net_pad pad);

/* Several local controllers (local_mask): pads[p] for every local player p (others ignored),
 * otherwise as n64net_input_set_local. n64net_input_set_local sets the first local player's pad
 * and leaves the other local players neutral. */
void n64net_input_set_local_pads(n64net_input *net, uint32_t tick, const n64net_pad pads[N64NET_INPUT_MAX_PLAYERS]);

/* --- Events -----------------------------------------------------------------
 * Up to N64NET_INPUT_MAX_EVENT bytes attached to this machine's next scheduled
 * tick (the tick the next set_local call schedules: its sample tick + delay),
 * in its first local player's stream. Every machine reads it when it plays that
 * tick, so a decision made on one machine (the host: "a CPU takes over player 3")
 * applies at the same tick everywhere and is replayed by rollback like an input.
 * Events are never predicted: a confirmed event for a tick already simulated
 * triggers a rollback to it. Returns 1, or 0 if an event is already waiting for
 * the next tick or size is 0 or too big. */
int n64net_input_set_event(n64net_input *net, const void *data, uint32_t size);

/* The event `player`'s machine attached to `tick` (player: that machine's first
 * local player; events of other players are always empty). Returns its size, 0
 * if none (or not received yet: then it counts as "none" for that tick until the
 * input arrives, like a prediction). Call after n64net_input_get for the tick. */
uint32_t n64net_input_get_event(n64net_input *net, int player, uint32_t tick, void *out, uint32_t cap);

/* --- Drop-outs ---------------------------------------------------------------
 * A player whose machine left. On the machine that decides (the session's host):
 * n64net_input_retire() picks the player's last tick everyone gets (what arrived
 * here without a gap) and a later tick at which the game changes the player
 * (`action`, up to N64NET_INPUT_MAX_EVENT bytes, opaque: "a CPU takes over",
 * "removed", "idle"), applies it here and announces it to every other machine
 * (repeated with the next input packets; the leaver's last inputs travel with it
 * for machines that missed some). Everywhere the player's inputs are then real up
 * to that tick and "nothing pressed" after it, nothing waits for it any more, and
 * a machine that already simulated past either point gets a rollback request.
 * Each machine's game asks n64net_input_retired() every tick and makes the change
 * when it plays tick `apply_tick` (also in a resimulation: it is game state).
 * Returns 1 (and the apply tick), 0 if the player isn't remote or already left (a player a joiner took
 * over may leave again). */
int n64net_input_retire(n64net_input *net, int player, const void *action, uint32_t size, uint32_t *apply_tick);
/* 1 if `player` left (any machine), with the agreed ticks and the action. *size: in = cap, out = length. */
int n64net_input_retired(n64net_input *net, int player, uint32_t *last_tick, uint32_t *apply_tick, void *action,
                         uint32_t *size);
/* --- Joining a running match -------------------------------------------------
 * Every machine keeps the confirmed inputs of the whole match (the log: a few MB an hour). A machine
 * joining mid-game takes over retired players (a CPU or an idle player since their machine left):
 *  - The host calls n64net_input_admit(net, mask) with those players (the joiner's local_mask). It
 *    streams the log to the joiner (config.send_to), and when the joiner is almost caught up, picks a
 *    tick a couple of seconds ahead from which the players are live again and announces it to every
 *    machine.
 *  - The joiner starts the game the same way as everyone did (seed, settings) with config.joining = 1
 *    and fast-forwards: while n64net_input_catching_up() it runs every tick that
 *    n64net_input_ready() allows, as fast as it can, without pacing (no drawing or sound needed). Its
 *    inputs before the live tick are ignored (set_local may be called as usual).
 *  - Every machine's game asks n64net_input_rejoined() each tick and makes the players human again at
 *    that tick (the reverse of the retirement's change; also in a resimulation). Until then the
 *    players stay what the retirement made them, also on the joiner while it catches up.
 * Returns 1, or 0 if a player in mask isn't retired or already joining, or this is the joiner. */
int n64net_input_admit(n64net_input *net, uint32_t player_mask);
/* The joiner: 1 until it has played up to the tick its players go live at (fast-forward). */
/* Joining into a player nobody has played so far (a CPU since the start, an empty slot: on every machine in
 * neither local_mask nor remote_mask): the host calls n64net_input_add(net, mask) in place of
 * n64net_input_admit. From there it is the same: the joiner (config.joining = 1, local_mask = mask) catches up,
 * and every machine's n64net_input_rejoined() reports the tick from which the players are human (the game turns
 * its CPU into a human there, also in a resimulation). Before that tick their inputs are neutral, as always.
 * n64net_input_retired() never reports such a player (nobody left). Returns 1, or 0 if a player in mask is
 * someone's, has left (use admit), or a join is already under way. Sessions with such players must give
 * remote_mask explicitly (0 means "everyone not local", which would count the open players as remote). */
int n64net_input_add(n64net_input *net, uint32_t player_mask);
int n64net_input_catching_up(n64net_input *net);
/* Watching first (added 2026-11-19): the host calls n64net_input_hold_join(net, mask, 1) before
 * n64net_input_admit/add for those players to keep that joiner watching. It gets the log as usual and plays
 * along, but no live tick is announced (its players stay CPUs or idle) until the host calls
 * n64net_input_hold_join(net, mask, 0), e.g. once the host's player agreed. n64net_input_cancel_join(net, mask)
 * drops a join whose live tick isn't announced yet (the joiner left); n64net_input_admit(net, 0) drops all such.
 * Several joiners may be served at once (each with its own players). */
void n64net_input_hold_join(n64net_input *net, uint32_t player_mask, int hold);
int n64net_input_cancel_join(n64net_input *net, uint32_t player_mask);
/* The joiner: 1 if `tick` should be played fast-forward (not paced, drawn or heard): before the live tick, or,
 * while it isn't known (a held join), only when far behind the log's end; 0 = play it normally (watching, or
 * live). A machine that isn't joining always gets 0. */
int n64net_input_fast_forward(n64net_input *net, uint32_t tick);
/* 1 if `player` is human again (a joiner took it over) from *tick on. */
int n64net_input_rejoined(n64net_input *net, int player, uint32_t *tick);
/* Ticks in this machine's input log (the joiner: how much of the host's log has arrived) and the live tick
   once it is known (else UINT32_MAX): for a "catching up" progress display. */
uint32_t n64net_input_log_ticks(n64net_input *net, uint32_t *live_tick);

/* Remote players still taking part. */
int n64net_input_remote_players(n64net_input *net);

/* 1 if `tick` may be simulated now: every remote player's inputs are confirmed
 * up to at least tick - rollback_window (lockstep: up to tick). */
int n64net_input_ready(n64net_input *net, uint32_t tick);

/* The input of `player` for `tick`. Returns 1 if it is a prediction (a
 * remote input not received yet), else 0. The library remembers predictions
 * it handed out, to detect when a late input differs. */
int n64net_input_get(n64net_input *net, int player, uint32_t tick, n64net_pad *out);

/* Feed every received datagram. Returns 1 if it was an n64net input packet
 * (consumed), 0 otherwise. */
int n64net_input_handle_packet(n64net_input *net, const uint8_t *data, uint32_t size);

/* While waiting (n64net_input_ready returned 0): resends our latest inputs at
 * most every 10 ms, so a lost packet doesn't stall both sides. */
void n64net_input_resend(n64net_input *net);

/* If a remote input arrived for an already-simulated tick and differs from
 * the prediction used, returns 1 and the earliest such tick (once). */
int n64net_take_rollback(n64net_input *net, uint32_t *tick);

/* Like n64net_take_rollback, without consuming it. */
int n64net_peek_rollback(n64net_input *net, uint32_t *tick);

/* Switch between lockstep (0) and rollback at a tick boundary, e.g. lockstep
 * menus and rollback battles in one session. */
void n64net_input_set_window(n64net_input *net, uint32_t rollback_window);

/* --- Deep window (added 2026-11-18) ------------------------------------------
 * Guess through network spikes instead of waiting (the game, and its music, keep going): while rollback is on,
 * the window may grow from the one set with n64net_input_set_window up to max_window, as far as replays stay
 * within budget_usecs per frame. The game reports how long its replays take (n64net_input_note_replay; the
 * rollback driver does it itself) and the library allows window = budget / (cost of one replayed tick), so a
 * slow device or an expensive game gets less depth instead of spiralling into replays every frame. Until a
 * replay was measured, the base window applies. max_window 0 = off. */
void n64net_input_set_deep_window(n64net_input *net, uint32_t max_window, uint32_t budget_usecs);
/* A replay of `ticks` ticks took `usecs` (the game's own rollback code; the driver reports its own). */
void n64net_input_note_replay(n64net_input *net, uint32_t ticks, uint64_t usecs);
/* The window n64net_input_ready uses now (the base, or the deep one). */
uint32_t n64net_input_window(n64net_input *net);

/* Highest tick whose inputs are all confirmed (UINT32_MAX before any). */
uint32_t n64net_input_confirmed_tick(n64net_input *net);

/* Change the local input delay at run time (per side; the peer needs no
 * notice). Growing it repeats the last sample for the skipped ticks;
 * shrinking it drops samples that would land on already-scheduled ticks. */
void n64net_input_set_delay(n64net_input *net, uint32_t input_delay);

/* Automatic input delay: each side wishes for enough delay to cover the
 * one-way time of the 90th percentile of recent round trips plus 8 ms, plus
 * one tick for the frame phase, within [min_delay, max_delay]; machines apply the larger of their wishes, up
 * at once, down one tick after 8 calm seconds. max_delay 0 turns it off. In
 * lockstep this trades a little input lag for far fewer stalls; with
 * rollback, keep max_delay low (rollback hides the rest).
 *
 * One laggy machine doesn't slow the others: a machine whose every link needs more than max_delay (even its
 * best one) counts as laggy and says so in its packets. Its normal peers then leave it out of their wishes
 * and keep their own delay. The laggy machine takes a larger delay of its own (up to 250 ms), enough that its
 * delay plus each peer's covers their round trip, less up to 4 ticks of rollback it carries itself (its time
 * sync lets it run ahead by that much). So the others neither wait for it nor roll back for it; only its player
 * feels the lag. Between two machines (both laggy) each side covers half, as before. */
void n64net_input_set_auto_delay(n64net_input *net, uint32_t min_delay, uint32_t max_delay);
uint32_t n64net_input_get_delay(n64net_input *net);

/* --- Time sync -------------------------------------------------------------
 * Each side measures its advantage (its tick minus the newest remote tick it
 * has) and sends it with every input packet. When this side runs ahead of the
 * peer by 1.5+ ticks on average, this returns 1 at most every half second:
 * the game then skips one game step (re-presents the last frame), letting the
 * peer catch up. Call once per displayed frame, outside resimulation. */
int n64net_timesync_should_skip(n64net_input *net);

/* --- Sync check ------------------------------------------------------------
 * Record a hash of the game state after `tick` (kind: any small number, e.g.
 * 0 = battle, 1 = menus; compared only with the same kind). Record only
 * states whose inputs are all confirmed (tick <= n64net_input_confirmed_tick)
 * so a later rollback can't change them. Hashes travel to the peer; the
 * first mismatch is reported once. */
void n64net_sync_record(n64net_input *net, uint32_t tick, uint8_t kind, uint32_t hash);
/* 1 once a mismatch was seen; tick/kind of the first one. */
int n64net_sync_desynced(n64net_input *net, uint32_t *tick, uint8_t *kind);
uint32_t n64net_sync_matched(n64net_input *net); /* checks that matched so far */

/* --- Resync (getting back in step after a desync) ----------------------------
 * Instead of ending the match at a desync, the machines take the host's game state:
 *  - The host (the machine that decides; is_host) sees a desync and picks a hold tick H past every machine's
 *    present (its tick + window + delay + a margin), announced to every machine (repeated).
 *  - Every machine plays up to H and holds there: n64net_resync_hold(net, H) returns 1 (don't run the tick:
 *    re-present the last picture, keep receiving packets, call again next frame). Rollback games call it after
 *    n64net_rollback_frame (a rollback that comes in while holding is replayed first).
 *  - Once all inputs before H are confirmed (and no rollback is pending), each machine saves its state
 *    (save(): the whole simulation, state_size bytes, as rollback saves it). The host sends a hash of every
 *    960-byte piece; each other machine asks only for the pieces that differ from its own (a desync usually
 *    touches a few), checks the whole state's hash and loads it (load()). After load() the game's own copy
 *    of "the state before H" (its rollback slot) must be the loaded one (the rollback driver re-saves it at
 *    the next n64net_rollback_frame(H)).
 *  - The host goes on once every machine has loaded. The sync checks start again from H.
 * n64net_sync_desynced stays 1 until the resync is done. If it fails (no progress for 20 s, more than 3 in a
 * match, a machine already past H), n64net_resync_status says so: then end the match as before.
 * Packets: input type 8, see n64net_input.cpp. Machines without it ignore them (and never hold). */
void n64net_resync_enable(n64net_input *net, int is_host, uint32_t state_size,
                          void (*save)(void *user, uint8_t *out), void (*load)(void *user, const uint8_t *in),
                          void *user);
int n64net_resync_hold(n64net_input *net, uint32_t tick);
/* Live resync (no hold): set a capture function while the game can replay ticks (rollback running), NULL while it
 * can't (lockstep menus); call it again whenever that changes. The host picks live or hold for each resync from
 * its setting when it starts one; the others follow (a guest that can't replay then fails that resync).
 *  - capture(): copy the state the game has right now (cheap: what save() will encode). n64net calls it at the
 *    start of the hold tick H, and again whenever a rollback replays through H, until the copy is final (every
 *    input before H confirmed). Games using n64net_rollback_frame get this from the driver; others call
 *    n64net_resync_capture_point(net, t) at the start of every tick t they simulate, live or replayed.
 *  - save() then runs on a worker thread and encodes that copy (never live memory: the game goes on meanwhile).
 *  - n64net_resync_take(net, t, &from): call once per live frame, before simulating tick t (with
 *    n64net_rollback_frame the driver does it). On a guest, once the host's state is here, it calls load() (the
 *    host's state before tick `from`, written over the game's state now; n64net_rollback_callback_tick says
 *    `from` there) and returns 1: replay from `from` up to
 *    t with the inputs known now, as after a rollback. n64net_resync_hold returns 0 in this mode.
 * The sync checks start again after the tick the guest took the state at. */
void n64net_resync_set_live(n64net_input *net, void (*capture)(void *user));
void n64net_resync_capture_point(n64net_input *net, uint32_t tick);
int n64net_resync_take(n64net_input *net, uint32_t tick, uint32_t *from);
/* Host: start a resync without a desync (tests: a resync of states in step must find 0 pieces differing; later:
 * bringing a machine in). It counts toward the 3 per match. 0 = not possible (not the host, off, failed). */
int n64net_resync_request(n64net_input *net);
/* 0: none going, 1: one in progress (hold tick in *hold_tick), 2: the last one failed (end the match).
 * *done: resyncs completed in this match. Either pointer may be NULL. */
int n64net_resync_status(n64net_input *net, uint32_t *hold_tick, uint32_t *done);

/* --- Away / back -----------------------------------------------------------
 * The app is going to the background (iOS) or coming back: tells the peer,
 * which should wait longer before giving up (n64net_input_peer_away). */
void n64net_input_set_away(n64net_input *net, int away);
int n64net_input_peer_away(n64net_input *net);
/* Microseconds since the last packet from the peer (0 before any). */
uint64_t n64net_input_peer_silence_usecs(n64net_input *net);

/* --- Stats -----------------------------------------------------------------*/
typedef struct n64net_input_stats {
    uint32_t packets_sent, packets_received, packets_dropped; /* dropped: bad/foreign */
    uint32_t predictions, mispredictions, rollbacks;
    uint32_t rtt_avg_usecs, rtt_max_usecs;   /* recent round trips */
    int32_t local_advantage, remote_advantage;
    uint32_t timesync_skips;
    uint32_t input_delay;    /* this machine's input delay now (ticks) */
    uint32_t laggy;          /* 1: this machine's links are all slow, it takes the lag itself */
    uint32_t lag_excess;     /* ticks of rollback the laggy machine carries beyond its delay */
} n64net_input_stats;
void n64net_input_get_stats(n64net_input *net, n64net_input_stats *out);

/* --- Rollback driver (optional) -------------------------------------------
 * For games that snapshot their whole simulation. Call at the start of every
 * simulated frame with the tick about to run: if a rollback is pending, it
 * loads the state saved before the earliest mispredicted tick and calls
 * advance() once per tick up to (not including) `tick`, saving each state on
 * the way; then it saves the state before `tick`. advance() must run one game
 * tick (reading inputs with n64net_input_get, without drawing or sound) and
 * move the game's tick forward. Slots are tick % slot_count; slot_count must
 * exceed rollback_window + input_delay, unless swap is given (the anchor, see below). Returns the rollback
 * depth (0 = none, counted from where the replay started),
 * or -1 if the needed state was older than the ring (the peers may now differ). */
typedef struct n64net_rollback_callbacks {
    void (*save)(void *user, uint32_t slot);
    void (*load)(void *user, uint32_t slot);
    void (*advance)(void *user);
    void *user;
    uint32_t slot_count;
    /* Optional (added 2026-11-18; zero-fill the struct): exchange the contents of slots a and b, cheaply (swap
     * buffer pointers). With it the driver keeps one more snapshot, the anchor, in slot slot_count (so the game
     * provides slot_count + 1 slots): when the ring is about to overwrite a state a rollback might still need,
     * that state is swapped into the anchor. A rollback older than the ring then loads the anchor and replays
     * from it, so rollback_window may exceed slot_count: a deep window (e.g. 40) lets a game guess through a
     * network spike instead of waiting (its music keeps playing), with a ring of normal size. */
    void (*swap)(void *user, uint32_t a, uint32_t b);
} n64net_rollback_callbacks;
int n64net_rollback_frame(n64net_input *net, uint32_t tick, const n64net_rollback_callbacks *callbacks);
/* Inside a save/load/advance callback: the tick it is about (save/load: the
 * state before that tick; advance: the tick being run). */
uint32_t n64net_rollback_callback_tick(n64net_input *net);
/* 1 while n64net_rollback_frame is resimulating (inputs come from the ledger;
 * skip drawing, sound and n64net_input_set_local). */
int n64net_rollback_resimulating(n64net_input *net);

#ifdef __cplusplus
}
#endif
