/*
 * Coop Checkpoint - Gates of Hell mod DLL (goh_mods\coop_checkpoint.dll)
 * =======================================================================
 *
 * Saves in coop as in single player: the host's Esc menu has Save, Load and Restart with the game's own dialogs,
 * the missions' autosaves rotate in coop_autosave1..5, a save of any coop mission can be loaded (also after a
 * defeat, days later, or from another mission).  EVERY player of the match needs this DLL; no data mod, no mission
 * patch.
 *
 * Save: the host's menu asks its local dedicated server (shared memory "Local\goh_coop_checkpoint_<game pid>"),
 * which saves inside its quant and sends {"achievement" {nation "cs:S<id>"}} to every client: every peer writes
 * the game state at the same simulation step (server "coopsrv_<id>", host the chosen name, other players
 * "coopcli_<id>"), plus "<save>.coopmeta" (mission, players' ids, lobby map).  The mission command {"autosave"}
 * (a no-op in network games) does the same on the server.
 *
 * Load: "cs:L<id>" arms the load on every peer (marker %TEMP%\coop_checkpoint_reload_<role>.txt); the host leaves
 * the match, switches the lobby to the save's mission if needed and starts it; when that mission starts the
 * scene loader loads the save instead (same path block as "load game").  Fixes needed for a loaded match: quant
 * clock / master scheduler alignment, full trigger serialization on the server, script threads resumed, human
 * player ids kept, entity-map unregister of ids missing after a load.
 *
 * Log: %TEMP%\goh_coop_checkpoint_<exe name>.log
 */
#define GOH_MOD_NAME "coop_checkpoint"
#define GOH_MOD_VERSION "2.0.1"   /* this mod's own version (release tag <mod-id>-v<version>) */
#include "../../common/goh_common.h"
#include <shlobj.h>

/* ------------------------------------------------------------------ coop checkpoint: save */
/*
 * The mission-script command {"autosave"} (eCmd_autosave::execute) starts with
 *   call <is_network_session>; test al,al; jne <return>
 * so in coop it does nothing.  In single player it only raises an event and the game control writes
 * the save one frame later, i.e. after a number of quants that differs per PC.
 * In a network game this DLL replaces the command: it writes the save immediately, inside the quant
 * that runs the command.  Every PC (and the local server) runs that quant identically, so every peer
 * writes the same game state.  Network quants run on the main thread (the mp "game thread" is driven
 * by the frame event), which the DLL checks before saving.
 */
static const int SIG_AUTOSAVE_EXEC[] = {
  0x40,0x55,0x48,0x8D,0xAC,0x24,0x20,0xFF,0xFF,0xFF,0x48,0x81,0xEC,0xE0,0x01,0x00,0x00,
  0xE8,W,W,W,W,0x84,0xC0,0x0F,0x85,W,W,W,W,
  0x48,0x89,0x9C,0x24,0xF0,0x01,0x00,0x00,0x48,0x89,0xB4,0x24,0xF8,0x01,0x00,0x00 };
/* game control "gc:save":  cmp [rip+guard],eax; jg init; lea r8,[rsp+20h]; lea rdx,[rsp+40h];
 * lea rcx,[rip+save_manager]; call Save::CreateSave */
static const int SIG_GC_SAVE_CALL[] = {
  0x39,0x05,W,W,W,W,0x0F,0x8F,W,W,W,W,0x4C,0x8D,0x44,0x24,0x20,0x48,0x8D,0x54,0x24,0x40,
  0x48,0x8D,0x0D,W,W,W,W,0xE8 };


typedef void *(*CreateSaveFn)(void *manager, void *path_out, const MsvcString *name);
static CreateSaveFn g_create_save;
static BYTE *g_save_manager;
static volatile LONG *g_save_manager_guard;   /* MSVC thread-safe static guard: 0 / -1 = not ready */
static volatile LONG g_checkpoints;
/* lazy construction of the save manager (the dedicated server never builds it: no profile) */
typedef void (*InitThreadFn)(volatile LONG *guard);
static InitThreadFn g_init_thread_header, g_init_thread_footer;
static void *g_save_manager_vtable;

static int ensure_save_manager(void)
{
  LONG guard = *g_save_manager_guard;
  if (guard != 0 && guard != -1) return 1;
  if (g_init_thread_header == NULL) return 0;
  g_init_thread_header(g_save_manager_guard);          /* same protocol as the game's own init block */
  if (*g_save_manager_guard == -1) {
    *(void **) g_save_manager = g_save_manager_vtable;  /* eSceneSaveManager: vtable + 3 zeroed fields */
    memset(g_save_manager + 8, 0, 0x18);
    g_init_thread_footer(g_save_manager_guard);
    logf_("checkpoint: save manager constructed by the DLL");
  }
  guard = *g_save_manager_guard;
  return guard != 0 && guard != -1;
}

/* ------------------------------------------------------------------ coop checkpoint: reload state */
static char g_ckpt_archive[512];   /* "@/profiles/<id>/save/coop_ckpt" (archive of the last checkpoint) */
static char g_mission_path[512];   /* scene mission path of the current level (captured at load) */
static const char *g_role = "game"; /* "client" / "server": marker file name */
static volatile ULONGLONG g_busy_since;  /* GetTickCount64 at the start of a checkpoint save / load, 0 = idle */
static volatile DWORD g_busy_tid;
static const char *volatile g_busy_what = "";
static volatile LONG g_full_scripts;  /* > 0 while our checkpoint is saved / loaded */
static volatile LONG g_full_forced;
static volatile LONG g_ctx_logged;  /* SDL context flags logged once per save / load */
static void *volatile *g_exec_thread;   /* Helper::Thread "currently executing thread" global */
/* eBlock serializer: cmp qword [rip+current_thread],0; je <serialize>; ret; int3 */
static const int SIG_EXEC_THREAD_GUARD[] = { 0x48,0x83,0x3D,-1,-1,-1,-1,0x00,0x0F,0x84,-1,-1,-1,-1,0xC3,0xCC };
static DWORD g_force_flags = 0;    /* 0 = only log (the flags the client uses are not known yet) */


static void remember_checkpoint_path(const char *s, unsigned long long size)
{
  if (size == 0 || size >= sizeof g_ckpt_archive) return;
  memcpy(g_ckpt_archive, s, size);
  g_ckpt_archive[size] = 0;
  size_t n = strlen(g_ckpt_archive);
  if (n > 4 && _stricmp(g_ckpt_archive + n - 4, ".sav") == 0) g_ckpt_archive[n - 4] = 0;
  /* the loader appends "map.scn", "mission.scn", "game.scn" directly: the archive path ends with '/' */
  n = strlen(g_ckpt_archive);
  if (n > 0 && g_ckpt_archive[n - 1] != '/' && n + 1 < sizeof g_ckpt_archive) strcat(g_ckpt_archive, "/");
}

static int g_is_server;
static volatile LONG g_shot_written;
static void piece_table_load(const char *host_save, const char *own_save);
static void piece_table_free(void);
static volatile LONG g_piece_fixed, g_piece_same, g_piece_moved, g_piece_missing;
static int g_piece_n;    /* the current checkpoint has its screenshot */

/* "@/profiles/<id>/save/" of this PC (learned from a save path) */
static char g_save_prefix[400];
static void learn_save_prefix(const char *path)
{
  const char *s = strstr(path, "/save/");
  if (s == NULL) return;
  size_t n = (size_t) (s + 6 - path);
  char tmp[400];
  if (n + 2 >= sizeof tmp) return;
  size_t k = 0;
  if (path[0] != '@') tmp[k++] = '@';
  memcpy(tmp + k, path, n);
  tmp[k + n] = 0;
  if (strcmp(tmp, g_save_prefix) != 0) {
    strcpy(g_save_prefix, tmp);
    logf_("saves: profile save folder '%s'", g_save_prefix);
  }
}

/* The profile folder is the Steam account id (SteamID64 - 76561197960265728): known from the start of the game,
 * so loading works without a save made in this session (and on every player's PC). */
static DWORD WINAPI steam_prefix_thread(LPVOID unused)
{
  (void) unused;
  for (int i = 0; i < 240 && strstr(g_save_prefix, "profiles/") == NULL; i++) {
    HMODULE m = GetModuleHandleW(L"steam_api64.dll");
    if (m) {
      typedef void *(*UserFn)(void);
      typedef unsigned long long (*IdFn)(void *user);
      UserFn su = (UserFn) (void *) GetProcAddress(m, "SteamAPI_SteamUser_v021");
      IdFn gid = (IdFn) (void *) GetProcAddress(m, "SteamAPI_ISteamUser_GetSteamID");
      void *u = su ? su() : NULL;
      unsigned long long id = (u && gid) ? gid(u) : 0;
      if (id > 76561197960265728ULL && id < 76561197960265728ULL + 0x100000000ULL) {
        char p[64];
        snprintf(p, sizeof p, "@/profiles/%lu/save/", (unsigned long) (id - 76561197960265728ULL));
        learn_save_prefix(p);
        return 0;
      }
    }
    Sleep(500);
  }
  return 0;
}

/* Save::ScanSaves(manager): lists the profile's saves and mounts their archives.  A save written by an earlier run
 * of the game is not reachable ("File not found ... /map.scn") until a scan has run in this process: the dedicated
 * server never scans, a client only when its load dialog opens.  Every peer scans before a load. */
typedef void (*ScanSavesFn)(void *manager);
static ScanSavesFn g_scan_saves;
static int ensure_save_manager(void);
static BYTE *find_function_using_string(const char *s)
{
  size_t len = strlen(s) + 1;
  BYTE *str = NULL;
  for (SIZE_T i = 0; i + len < g_image_size; i++)
    if (g_base[i] == (BYTE) s[0] && memcmp(g_base + i, s, len) == 0) { str = g_base + i; break; }
  if (str == NULL) return NULL;
  for (BYTE *p = g_text; p + 7 < g_text + g_text_size; p++) {
    if (p[0] != 0x48 || p[1] != 0x8D || (p[2] & 0xC7) != 0x05) continue;     /* lea r64,[rip+disp32] */
    if (p + 7 + *(INT32 *) (p + 3) != str) continue;
    BYTE *f = p;
    while (f > g_text && !(f[-1] == 0xCC && f[-2] == 0xCC)) f--;           /* back to the int3 padding */
    return f;
  }
  return NULL;
}
static void scan_saves(void)
{
  if (g_scan_saves == NULL || !ensure_save_manager()) return;
  g_scan_saves(g_save_manager);
  logf_("saves: save folder scanned (archives mounted)");
}

/* does the save "<prefix><name>/" (VFS "@/profiles/<id>/save/") exist on disk?  Documents\My Games\gates of hell */
static int save_file_exists(const char *archive)
{
  const char *p = strstr(archive, "profiles/");
  if (p == NULL) return 0;
  wchar_t docs[MAX_PATH];
  if (FAILED(SHGetFolderPathW(NULL, CSIDL_PERSONAL, NULL, 0, docs))) return 0;
  wchar_t path[MAX_PATH * 2];
  int k = swprintf(path, MAX_PATH * 2, L"%ls\\My Games\\gates of hell\\", docs);
  for (; *p && k < MAX_PATH * 2 - 8; p++) path[k++] = (wchar_t) (*p == '/' ? '\\' : (BYTE) *p);
  while (k > 0 && path[k - 1] == L'\\') k--;
  path[k] = 0;
  wcscat(path, L".sav");
  DWORD a = GetFileAttributesW(path);
  if (a == INVALID_FILE_ATTRIBUTES) logf_("saves: '%ls' not found", path);
  return a != INVALID_FILE_ATTRIBUTES;
}

/* the host's coop saves (names, one per line) in "<profile>\save\coop_saves.txt": the load / save lists of a
 * coop match show only these, single player hides them */
static int registry_path(wchar_t *out, size_t cap)
{
  const char *p = strstr(g_save_prefix, "profiles/");
  wchar_t docs[MAX_PATH];
  if (p == NULL || FAILED(SHGetFolderPathW(NULL, CSIDL_PERSONAL, NULL, 0, docs))) return 0;
  int k = swprintf(out, cap, L"%ls\\My Games\\gates of hell\\", docs);
  for (; *p && k < (int) cap - 20; p++) out[k++] = (wchar_t) (*p == '/' ? '\\' : (BYTE) *p);
  out[k] = 0;
  wcscat(out, L"coop_saves.txt");
  return 1;
}
static int registry_has(const char *name)
{
  wchar_t path[MAX_PATH * 2];
  if (!registry_path(path, MAX_PATH * 2)) return 0;
  FILE *f = _wfopen(path, L"r");
  if (f == NULL) return 0;
  char line[160];
  int found = 0;
  while (!found && fgets(line, sizeof line, f)) {
    line[strcspn(line, "\r\n")] = 0;
    found = _stricmp(line, name) == 0;
  }
  fclose(f);
  return found;
}
static void registry_add(const char *name)
{
  if (registry_has(name)) return;
  wchar_t path[MAX_PATH * 2];
  if (!registry_path(path, MAX_PATH * 2)) { logf_("ERROR: saves: coop save list path unknown"); return; }
  FILE *f = _wfopen(path, L"a");
  if (f == NULL) { logf_("ERROR: saves: coop save list not writable"); return; }
  fprintf(f, "%s\n", name);
  fclose(f);
}

/* a coop save deleted in the game's dialog (its <name>.sav is gone): forget it and delete what belongs to it on this
 * PC (its metadata, the local server's copy "coopsrv_<id>" and that copy's metadata).  Host, at every list scan. */
static void save_folder_path(const char *file, const wchar_t *ext, wchar_t *out, size_t cap);
static unsigned save_hash(const char *s);
static void registry_prune(void)
{
  wchar_t path[MAX_PATH * 2], tmp[MAX_PATH * 2 + 8];
  if (!registry_path(path, MAX_PATH * 2)) return;
  FILE *f = _wfopen(path, L"r");
  if (f == NULL) return;
  char kept[64][160];
  int n = 0, dropped = 0;
  char line[160];
  while (fgets(line, sizeof line, f)) {
    line[strcspn(line, "\r\n")] = 0;
    if (line[0] == 0) continue;
    wchar_t sav[MAX_PATH * 2];
    save_folder_path(line, L".sav", sav, MAX_PATH * 2);
    if (sav[0] == 0 || GetFileAttributesW(sav) != INVALID_FILE_ATTRIBUTES) {
      if (n < 64) strcpy(kept[n++], line);
      else { fclose(f); return; }   /* long list: left as it is */
      continue;
    }
    char srv[40];
    snprintf(srv, sizeof srv, "coopsrv_%08x", save_hash(line));
    const char *names[2] = { line, srv };
    for (int i = 0; i < 2; i++) {
      wchar_t q[MAX_PATH * 2];
      save_folder_path(names[i], L".coopmeta", q, MAX_PATH * 2);
      if (q[0]) DeleteFileW(q);
      if (i == 1) { save_folder_path(names[i], L".sav", q, MAX_PATH * 2); if (q[0]) DeleteFileW(q); }
    }
    logf_("saves: coop save '%s' was deleted: its server copy and metadata removed", line);
    dropped++;
  }
  fclose(f);
  if (dropped == 0) return;
  swprintf(tmp, MAX_PATH * 2 + 8, L"%ls.tmp", path);
  f = _wfopen(tmp, L"w");
  if (f == NULL) return;
  for (int i = 0; i < n; i++) fprintf(f, "%s\n", kept[i]);
  int ok = fflush(f) == 0;
  fclose(f);
  if (!ok || !MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) DeleteFileW(tmp);
}

/* ---- per-save metadata: "<save>.coopmeta" next to "<save>.sav" (every peer, for its own copy) ----
 * line "mission <scene mission path>", line "players <start id> <count>" (the normal start of that mission).
 * A save can then be loaded from another mission: every peer arms the reload for the save's mission and its ids. */
static void save_folder_path(const char *file, const wchar_t *ext, wchar_t *out, size_t cap)
{
  const char *p = strstr(g_save_prefix, "profiles/");
  wchar_t docs[MAX_PATH];
  out[0] = 0;
  if (p == NULL || strpbrk(file, "/\\:") != NULL || FAILED(SHGetFolderPathW(NULL, CSIDL_PERSONAL, NULL, 0, docs))) return;
  int k = swprintf(out, cap, L"%ls\\My Games\\gates of hell\\", docs);
  for (; *p && k < (int) cap - 200; p++) out[k++] = (wchar_t) (*p == '/' ? '\\' : (BYTE) *p);
  for (const char *q = file; *q && k < (int) cap - 16; q++) out[k++] = (wchar_t) (BYTE) *q;
  out[k] = 0;
  wcscat(out, ext);
}
static int meta_path(const char *file, wchar_t *out, size_t cap)
{
  const char *p = strstr(g_save_prefix, "profiles/");
  wchar_t docs[MAX_PATH];
  if (p == NULL || strpbrk(file, "/\\:") != NULL || FAILED(SHGetFolderPathW(NULL, CSIDL_PERSONAL, NULL, 0, docs))) return 0;
  int k = swprintf(out, cap, L"%ls\\My Games\\gates of hell\\", docs);
  for (; *p && k < (int) cap - 200; p++) out[k++] = (wchar_t) (*p == '/' ? '\\' : (BYTE) *p);
  for (const char *q = file; *q && k < (int) cap - 12; q++) out[k++] = (wchar_t) (BYTE) *q;
  out[k] = 0;
  wcscat(out, L".coopmeta");
  return 1;
}
/* the save name of an archive "<prefix><name>/" */
static void archive_file(const char *archive, char *out, size_t cap)
{
  const char *s = strstr(archive, "/save/");
  s = s ? s + 6 : archive;
  size_t n = strcspn(s, "/");
  if (n >= cap) n = cap - 1;
  memcpy(out, s, n);
  out[n] = 0;
}
static void write_meta(const char *file, const char *mission, int base, int count, const char *map)
{
  wchar_t path[MAX_PATH * 2], tmp[MAX_PATH * 2 + 8];
  if (!meta_path(file, path, MAX_PATH * 2) || mission[0] == 0) { logf_("ERROR: saves: metadata of '%s' not written", file); return; }
  swprintf(tmp, MAX_PATH * 2 + 8, L"%ls.tmp", path);
  FILE *f = _wfopen(tmp, L"w");
  if (f == NULL) { logf_("ERROR: saves: metadata of '%s' not writable", file); return; }
  fprintf(f, "mission %s\n", mission);
  if (base >= 0 && count > 0) fprintf(f, "players %d %d\n", base, count);
  if (map && map[0]) fprintf(f, "map %s\n", map);
  int ok = fflush(f) == 0;
  fclose(f);
  if (ok && MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    logf_("saves: '%s' is a save of '%s' (players after %d, %d)", file, mission, base, count);
  else { DeleteFileW(tmp); logf_("ERROR: saves: metadata of '%s' not saved", file); }
}
static int read_meta(const char *file, char *mission, size_t cap, int *base, int *count)
{
  wchar_t path[MAX_PATH * 2];
  mission[0] = 0; *base = -1; *count = 0;
  if (!meta_path(file, path, MAX_PATH * 2)) return 0;
  FILE *f = _wfopen(path, L"r");
  if (f == NULL) return 0;
  char line[600];
  while (fgets(line, sizeof line, f)) {
    line[strcspn(line, "\r\n")] = 0;
    if (strncmp(line, "mission ", 8) == 0 && strlen(line + 8) < cap) strcpy(mission, line + 8);
    else if (strncmp(line, "players ", 8) == 0 && sscanf(line + 8, "%d %d", base, count) != 2) { *base = -1; *count = 0; }
  }
  fclose(f);
  if (*base < 0 || *base >= 0x12 || *count <= 0) { *base = -1; *count = 0; }
  return mission[0] != 0;
}
/* the lobby map ("<mission>:<n>") in a host's save metadata */
static int read_meta_map(const char *file, char *map, size_t cap)
{
  wchar_t path[MAX_PATH * 2];
  map[0] = 0;
  if (!meta_path(file, path, MAX_PATH * 2)) return 0;
  FILE *f = _wfopen(path, L"r");
  if (f == NULL) return 0;
  char line[600];
  while (fgets(line, sizeof line, f)) {
    line[strcspn(line, "\r\n")] = 0;
    if (strncmp(line, "map ", 4) == 0 && strlen(line + 4) < cap) strcpy(map, line + 4);
  }
  fclose(f);
  return map[0] != 0;
}

static void save_meta_now(const char *file);
static int checkpoint_save_as(const char *save_name)
{
  if (!ensure_save_manager()) { logf_("checkpoint: save manager not available, skipped"); return 0; }
  INT32 clock = 0;
  if (g_quant_control) safe_read(g_quant_control + 0x48, &clock, sizeof clock);
  /* the name is a const std::string& for CreateSave: an inline buffer (<= 15 chars) or our own heap block,
   * only read by the game */
  MsvcString name;
  memset(&name, 0, sizeof name);
  size_t len = strlen(save_name);
  char *heap = NULL;
  if (len <= 15) { memcpy(name.u.buf, save_name, len); name.cap = 15; }
  else {
    heap = (char *) malloc(len + 1);
    if (heap == NULL) return 0;
    memcpy(heap, save_name, len + 1);
    name.u.ptr = heap;
    name.cap = len;
  }
  name.size = len;
  BYTE *path = (BYTE *) calloc(1, 0x80);     /* save path object (0x28 bytes); leaked on purpose */
  if (path == NULL) { free(heap); return 0; }
  logf_("checkpoint #%ld: saving '%s' at quant clock %d", (long) InterlockedIncrement(&g_checkpoints),
        save_name, (int) clock);
  ULONGLONG t0 = GetTickCount64();
  LONG forced0 = g_full_forced;
  InterlockedIncrement(&g_full_scripts);
  /* The serializer of a trigger's actions (Helper::Thread::eBlock) writes nothing while a script thread
   * is executing (global "current thread", set by the thread step function).  On the server our save
   * runs inside the autosave command of a script thread: clear it for the duration of the save. */
  void *exec_thread = g_exec_thread ? *g_exec_thread : NULL;
  if (g_exec_thread) *g_exec_thread = NULL;
  g_busy_tid = GetCurrentThreadId(); g_busy_what = "checkpoint save"; g_busy_since = GetTickCount64();
  g_shot_written = 0;
  g_create_save(g_save_manager, path, &name);
  g_shot_written = 0;
  g_busy_since = 0;
  if (g_exec_thread) *g_exec_thread = exec_thread;
  InterlockedDecrement(&g_full_scripts);
  g_ctx_logged = 0;
  if (g_full_forced != forced0) logf_("checkpoint: %ld triggers serialized in the save", (long) (g_full_forced - forced0));
  MsvcString *p = (MsvcString *) path;
  const char *s = p->cap > 15 ? p->u.ptr : p->u.buf;
  logf_("checkpoint written in %llu ms: %.200s", (unsigned long long) (GetTickCount64() - t0),
        (p->size > 0 && p->size < 400) ? s : "?");
  free(heap);
  if (p->size > 0 && p->size < 400) {
    remember_checkpoint_path(s, p->size);
    learn_save_prefix(g_ckpt_archive);
    save_meta_now(save_name);
    return 1;
  }
  return 0;
}

/* ---- script threads in checkpoints (dedicated server) ----
 * A trigger's actions run as a script thread (Helper::Thread::eExecuter, kept in the eManager vector).  The save
 * writes every thread with a current statement (+0x28 != 0) in game.scn {Threads} (position, delays, loop
 * counters), and a reloaded checkpoint resumes them.  Two cases were lost:
 *  - the thread that runs {"autosave"} itself: the step function (1.067 0x818b30) clears +0x28 while a statement
 *    executes, and a trigger whose first actions run at once is not even in the vector yet (it is added after
 *    its first step).  So everything after an autosave in a mission trigger was dropped by a reload (music,
 *    waypoints, the next waves...).  During our save the thread gets its autosave statement back (recorded by a
 *    redirect of the step's execute call) and, if needed, a temporary place at the end of the vector.  After a
 *    reload it resumes at that statement: the DLL recognises the repeated autosave (same restored thread, same
 *    statement) and does not save again.
 *  - nothing else: delays and loops of the other threads were already in the server's checkpoints (since the
 *    script-thread global is cleared during the save). */
typedef char (*StmtExecFn)(void *stmt);
static StmtExecFn g_stmt_exec_orig;
static void *volatile g_cur_thread, *volatile g_cur_stmt;   /* statement being executed and its thread */
static BYTE *volatile *g_thread_vec;   /* eManager vector: [0] begin, [1] end, [2] capacity (void * items) */
static void **g_resume;                /* after a reload: (thread, current statement) pairs of the restored threads */
static int g_resume_n;

static char on_stmt_exec(void *stmt)
{
  void *pt = g_cur_thread, *ps = g_cur_stmt;
  g_cur_thread = g_exec_thread ? *g_exec_thread : NULL;
  g_cur_stmt = stmt;
  char r = g_stmt_exec_orig(stmt);
  g_cur_thread = pt;
  g_cur_stmt = ps;
  return r;
}

/* name of a thread's trigger (std::string at trigger+0x100), or "waypoint" */
static const char *thread_name(BYTE *thread, char *buf, size_t cap)
{
  BYTE *trigger = NULL;
  snprintf(buf, cap, "?");
  if (!safe_read(thread + 0x18, &trigger, sizeof trigger)) return buf;
  if (trigger == NULL) { snprintf(buf, cap, "(waypoint)"); return buf; }
  return msvc_cstr((const MsvcString *) (trigger + 0x100), buf, cap);
}

/* before the server's checkpoint: give the running thread its autosave statement back.  Returns flags for
 * thread_after_save: 1 = statement set, 2 = added to the vector */
static int thread_before_save(void)
{
  BYTE *thr = g_exec_thread ? (BYTE *) *g_exec_thread : NULL;
  if (g_thread_vec == NULL || thr == NULL) return 0;
  char name[128];
  thread_name(thr, name, sizeof name);
  if (g_cur_thread != thr || g_cur_stmt == NULL || *(void *volatile *) (thr + 0x28) != NULL) {
    logf_("checkpoint: running script thread of '%s' not recognised: its actions after the autosave are not saved", name);
    return 0;
  }
  *(void *volatile *) (thr + 0x28) = g_cur_stmt;
  int r = 1;
  BYTE **it = (BYTE **) g_thread_vec[0], **end = (BYTE **) g_thread_vec[1];
  int listed = 0;
  for (; it < end; it++) if (*it == thr) { listed = 1; break; }
  if (!listed) {
    if (g_thread_vec[1] < g_thread_vec[2]) {
      *(BYTE **) g_thread_vec[1] = thr;
      g_thread_vec[1] += sizeof(void *);
      r |= 2;
    } else {
      logf_("checkpoint: thread list of '%s' full: its actions after the autosave are not saved", name);
    }
  }
  logf_("checkpoint: script thread of '%s' saved at its autosave%s", name, (r & 2) ? " (added to the thread list for the save)" : "");
  return r;
}

static void thread_after_save(int flags)
{
  BYTE *thr = g_exec_thread ? (BYTE *) *g_exec_thread : NULL;
  if (flags == 0 || thr == NULL) return;
  if ((flags & 2) && g_thread_vec[1] > g_thread_vec[0] && *(BYTE **) (g_thread_vec[1] - sizeof(void *)) == thr)
    g_thread_vec[1] -= sizeof(void *);
  *(void *volatile *) (thr + 0x28) = NULL;
}

/* after a reload: remember where every restored thread stands */
static void threads_after_load(void)
{
  free(g_resume);
  g_resume = NULL;
  g_resume_n = 0;
  if (g_thread_vec == NULL) return;
  BYTE **it = (BYTE **) g_thread_vec[0], **end = (BYTE **) g_thread_vec[1];
  int n = (int) (end - it);
  logf_("RELOAD: %d script threads restored", n);
  if (n <= 0) return;
  g_resume = (void **) calloc((size_t) n * 2, sizeof(void *));
  if (g_resume == NULL) return;
  char name[128];
  for (int i = 0; i < n; i++) {
    g_resume[2 * i] = it[i];
    g_resume[2 * i + 1] = *(void **) (it[i] + 0x28);
    if (i < 16) logf_("   thread %d: %s", i, thread_name(it[i], name, sizeof name));
  }
  g_resume_n = n;
}

/* a restored thread repeating the autosave it was saved at: returns 1 (the command must do nothing) */
static int resumed_autosave(void)
{
  BYTE *thr = g_exec_thread ? (BYTE *) *g_exec_thread : NULL;
  if (g_resume_n == 0 || thr == NULL || g_cur_thread != thr) return 0;
  for (int i = 0; i < g_resume_n; i++) {
    if (g_resume[2 * i] != thr || g_resume[2 * i + 1] != g_cur_stmt) continue;
    g_resume[2 * i] = NULL;
    char name[128];
    logf_("RELOAD: thread of '%s' resumed at its autosave: not saved again, the rest of its actions follows",
          thread_name(thr, name, sizeof name));
    return 1;
  }
  return 0;
}

/* step: mov [rsi+28h],rbp; mov rcx,rbx; mov rdi,[rip+current]; mov [rip+current],rsi; call <execute>;
 *       mov [rip+current],rdi; test al,al */
static const int SIG_THREAD_STEP_EXEC[] = {
  0x48,0x89,0x6E,0x28,0x48,0x8B,0xCB,0x48,0x8B,0x3D,W,W,W,W,0x48,0x89,0x35,W,W,W,W,0xE8,W,W,W,W,
  0x48,0x89,0x3D,W,W,W,W,0x84,0xC0 };
/* eManager: write every thread: mov rbx,[rip+begin]; mov rsi,rcx; mov rdi,[rip+end]; ...; cmp qword [rcx+28h],0 */
static const int SIG_THREADS_SAVE[] = {
  0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x74,0x24,0x10,0x57,0x48,0x83,0xEC,0x20,0x48,0x8B,0x1D,W,W,W,W,0x48,0x8B,
  0xF1,0x48,0x8B,0x3D,W,W,W,W,0x48,0x3B,0xDF,0x74,W,0x48,0x8B,0x0B,0x48,0x83,0x79,0x28,0x00,0x74,W,0x48,0x8B,0xD6,0xE8 };
static void install_script_threads(void)
{
  BYTE *st = NULL, *sv = NULL;
  int n1 = scan(SIG_THREAD_STEP_EXEC, COUNT(SIG_THREAD_STEP_EXEC), &st);
  int n2 = scan(SIG_THREADS_SAVE, COUNT(SIG_THREADS_SAVE), &sv);
  if (n1 != 1 || n2 != 1 || g_exec_thread == NULL) {
    logf_("ERROR: script threads: step %d, save %d matches, thread global %s: "
          "actions after an autosave are not kept", n1, n2, g_exec_thread ? "ok" : "missing");
    return;
  }
  BYTE *cur = st + 14 + *(INT32 *) (st + 10);
  if (cur != (BYTE *) g_exec_thread) { logf_("ERROR: script threads: unexpected current-thread global"); return; }
  g_thread_vec = (BYTE *volatile *) (sv + 22 + *(INT32 *) (sv + 18));
  if (!redirect_call(st + 21, (void *) on_stmt_exec, (void **) &g_stmt_exec_orig)) {
    logf_("ERROR: script threads: step call not redirected");
    g_thread_vec = NULL;
    return;
  }
  logf_("script threads: step call +0x%llx, thread list +0x%llx",
        (unsigned long long) (st + 21 - g_base), (unsigned long long) ((BYTE *) g_thread_vec - g_base));
}

/* ---- server -> clients: replicate the autosave command ----
 * In coop the mission script runs only on the server.  Commands that clients must see are sent as an
 * eSceneActionCommand (net id 0x67) naming the script command; the client re-creates the command by
 * name and runs its execute (default slot 8 = jmp [vtable+38h]) inside its own command stream.
 * eCmd_entity_manager::execute (and 11 more) does exactly:
 *   call <is_network_server>; test al,al; je skip
 *   lea rax,[eSceneActionCommand vtable]; mov [rsp+28h],67h; mov [rsp+20h],rax; lea rcx,[rsp+20h]
 *   xor eax,eax; mov [rsp+30h],rbx(command); mov [rsp+38h],rax; mov [rsp+80h],rax; mov [rsp+40h],2
 *   call <send>                                                                                     */
static const int SIG_REPLICATE[] = {
  0xE8,W,W,W,W,0x84,0xC0,0x74,W,0x48,0x8D,0x05,W,W,W,W,0xC7,0x44,0x24,0x28,0x67,0x00,0x00,0x00,
  0x48,0x89,0x44,0x24,0x20,0x48,0x8D,0x4C,0x24,0x20,0x33,0xC0,0x48,0x89,0x5C,0x24,0x30,0x48,0x89,
  0x44,0x24,0x38,0x48,0x89,0x84,0x24,0x80,0x00,0x00,0x00,0xC7,0x44,0x24,0x40,0x02,0x00,0x00,0x00,0xE8 };
typedef char (*BoolFn)(void);
typedef void (*SendFn)(void *command);
static BoolFn g_is_net_server;
static SendFn g_send_command;
static void *g_action_vtable;
static int g_replicate;                        /* set on the dedicated server only */
static volatile LONG g_in_autosave;

static int find_replication(void)
{
  BYTE *at = NULL;
  int n = scan(SIG_REPLICATE, COUNT(SIG_REPLICATE), &at);
  if (n < 1) { logf_("ERROR: checkpoint: replication pattern not found"); return 0; }
  g_is_net_server = (BoolFn) (at + 5 + *(INT32 *) (at + 1));
  g_action_vtable = at + 16 + *(INT32 *) (at + 12);
  g_send_command = (SendFn) (at + COUNT(SIG_REPLICATE) + 4 + *(INT32 *) (at + COUNT(SIG_REPLICATE)));
  logf_("checkpoint: replication ready (%d call sites): is_server +0x%llx, action vtable +0x%llx, send +0x%llx", n,
        (unsigned long long) ((BYTE *) g_is_net_server - g_base), (unsigned long long) ((BYTE *) g_action_vtable - g_base),
        (unsigned long long) ((BYTE *) g_send_command - g_base));
  return 1;
}

static void replicate_command(void *command)
{
  if (!g_is_net_server()) { logf_("checkpoint: not the network server, autosave not replicated"); return; }
  __attribute__((aligned(16))) BYTE cmd[0x80];
  memset(cmd, 0, sizeof cmd);
  *(void **) (cmd + 0x00) = g_action_vtable;      /* eSceneActionCommand */
  *(DWORD *) (cmd + 0x08) = 0x67;                 /* net command id */
  *(void **) (cmd + 0x10) = command;              /* the script command (by name on the client) */
  *(DWORD *) (cmd + 0x20) = 2;                    /* plain script command */
  g_send_command(cmd);
  void **holder = *(void ***) (cmd + 0x60);       /* parameter holder, normally none */
  if (holder != NULL) {
    typedef void (*DestroyFn)(void *self, int heap);
    ((DestroyFn) (*(void ***) holder)[4])(holder, (BYTE *) holder != cmd + 0x28);
  }
  char nm[64];
  const char *(*name_of)(void *) = (const char *(*)(void *)) (*(void ***) command)[1];
  safe_read(name_of(command), nm, sizeof nm - 1);
  nm[sizeof nm - 1] = 0;
  logf_("checkpoint: '%s' command sent to the clients", nm);
}

static void arm_reload(void);
static void auto_restart_request(void);
static char g_fallback_mission[300];   /* mission of a save without metadata (from the host's load dialog) */
static char g_switch_map[300];         /* host: lobby map "<mission>:<n>" of the save being loaded */

/* ---- server -> every client: a short text in an achievement command ----
 * The save / load requests of the host's menu reach the clients as {"achievement" {nation "cs:S<id>"}} (save) or
 * "cs:L<id>" (load): the command is made by the game's own script-command factory (by name, as the clients do
 * when they receive one), its nation std::string (+0x18, inline up to 15 chars) is set and the command is sent
 * like the autosave one, so every client runs it at the same point of its command stream.  Our hook on
 * eCmd_achievement::execute takes it on the clients (a network game unlocks nothing anyway). */
typedef void *(*CmdFactoryFn)(const MsvcString *name, int flags);
static CmdFactoryFn g_cmd_factory;
/* eSceneActionCommand reader: xor edx,edx; lea rcx,[rsp+30h]; movzx r15d,byte [rax]; call <factory>;
 * mov r14,rax; test rax,rax */
static const int SIG_CMD_FACTORY_CALL[] = {
  0x33,0xD2,0x48,0x8D,0x4C,0x24,0x30,0x44,0x0F,0xB6,0x38,0xE8,W,W,W,W,0x4C,0x8B,0xF0,0x48,0x85,0xC0 };

static int send_text_to_clients(const char *text)
{
  size_t len = strlen(text);
  if (g_cmd_factory == NULL || !g_replicate || len > 15) { logf_("ERROR: saves: cannot send '%s' to the clients", text); return 0; }
  MsvcString n;
  memset(&n, 0, sizeof n);
  memcpy(n.u.buf, "achievement", 12);
  n.size = 11;
  n.cap = 15;
  BYTE *cmd = (BYTE *) g_cmd_factory(&n, 0);
  if (cmd == NULL) { logf_("ERROR: saves: achievement command not created"); return 0; }
  MsvcString *nation = (MsvcString *) (cmd + 0x18);
  if (nation->cap != 15 || nation->size != 0) logf_("WARNING: saves: unexpected new achievement command (cap %llu)", nation->cap);
  memcpy(nation->u.buf, text, len + 1);
  nation->size = len;
  nation->cap = 15;
  replicate_command(cmd);
  logf_("saves: '%s' sent to the clients", text);
  typedef void (*DtorFn)(void *self, int flags);
  ((DtorFn) (*(void ***) cmd)[0])(cmd, 1);
  return 1;
}

/* ---- host game <-> its local dedicated server: shared memory "Local\goh_coop_checkpoint_<game pid>" ----
 * Only the host saves and loads: its menu writes a request, the local server (started with -owner <game pid>)
 * runs it inside its next quant. */
typedef struct {
  volatile LONG seq;        /* request number (game) */
  volatile LONG op;         /* 1 save, 2 load */
  char name[128];           /* save name chosen in the menu */
  char prefix[400];           /* "@/profiles/<id>/save/" of the host */
  char mission[300];          /* load: the save's lobby map "<mission>:<n>" (for saves without metadata) */
  volatile LONG done_seq;   /* last request handled (server) */
  volatile LONG result;     /* 1 ok, 0 failed (server) */
  volatile LONG server_pid; /* the local dedicated server connected to this game (0 = none) */
} CkptIpc;
enum { IPC_SAVE = 1, IPC_LOAD = 2 };
static CkptIpc *g_ipc;
static LONG g_ipc_seen;

static unsigned save_hash(const char *s)
{
  unsigned h = 2166136261u;
  for (; *s; s++) { h ^= (BYTE) *s; h *= 16777619u; }
  return h;
}

static DWORD owner_pid(void)
{
  const wchar_t *cl = GetCommandLineW();
  const wchar_t *o = wcsstr(cl, L"-owner");
  if (o == NULL) return 0;
  o += 6;
  while (*o == L' ' || *o == L'\t' || *o == L'"') o++;
  return (DWORD) wcstoul(o, NULL, 10);
}

static void ipc_create(void)   /* game client */
{
  wchar_t nm[96];
  swprintf(nm, 96, L"Local\\goh_coop_checkpoint_%lu", (unsigned long) GetCurrentProcessId());
  HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(CkptIpc), nm);
  if (h == NULL) { logf_("ERROR: saves: shared memory not created (%lu)", GetLastError()); return; }
  g_ipc = (CkptIpc *) MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(CkptIpc));
  if (g_ipc) logf_("saves: shared memory for the local server ready");
}

static DWORD WINAPI ipc_open_thread(LPVOID unused)   /* dedicated server */
{
  (void) unused;
  DWORD pid = owner_pid();
  if (pid == 0) { logf_("saves: no -owner on the command line: host menu saves disabled"); return 0; }
  wchar_t nm[96];
  swprintf(nm, 96, L"Local\\goh_coop_checkpoint_%lu", (unsigned long) pid);
  for (int i = 0; i < 600 && g_ipc == NULL; i++) {
    HANDLE h = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, nm);
    if (h != NULL) {
      CkptIpc *p = (CkptIpc *) MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(CkptIpc));
      if (p) {
        g_ipc_seen = p->seq;
        p->server_pid = (LONG) GetCurrentProcessId();
        MemoryBarrier();
        g_ipc = p;
        logf_("saves: connected to the host game (pid %lu)", (unsigned long) pid);
      }
      break;
    }
    Sleep(1000);
  }
  return 0;
}

/* server, inside the quant: run the host's request */
static void server_poll_ipc(void)
{
  CkptIpc *ipc = g_ipc;
  if (ipc == NULL) return;
  LONG s = ipc->seq;
  if (s == g_ipc_seen) return;
  g_ipc_seen = s;
  MemoryBarrier();
  char name[128], prefix[400];
  memcpy(name, ipc->name, sizeof name); name[sizeof name - 1] = 0;
  memcpy(prefix, ipc->prefix, sizeof prefix); prefix[sizeof prefix - 1] = 0;
  LONG op = ipc->op;
  if (prefix[0]) learn_save_prefix(prefix);
  unsigned h = save_hash(name);
  int ok = 0;
  char text[16], file[40];
  snprintf(file, sizeof file, "coopsrv_%08x", h);
  if (g_mission_path[0] == 0) logf_("saves: request %ld ignored: no mission running", (long) s);
  else if (op == IPC_SAVE) {
    logf_("saves: host saves '%s' (server copy '%s')", name, file);
    ok = checkpoint_save_as(file);
    snprintf(text, sizeof text, "cs:S%08x", h);
    if (ok) ok = send_text_to_clients(text);
  } else if (op == IPC_LOAD) {
    char archive[512];
    snprintf(archive, sizeof archive, "%s%s/", prefix[0] ? prefix : g_save_prefix, file);
    logf_("saves: host loads '%s' (server copy '%s')", name, archive);
    scan_saves();
    if (save_file_exists(archive)) {
      strcpy(g_ckpt_archive, archive);
      char m[300];
      memcpy(m, ipc->mission, sizeof m); m[sizeof m - 1] = 0;
      char *colon = strrchr(m, ':');
      if (colon && strchr(m, '/') && colon > strrchr(m, '/')) *colon = 0;
      strcpy(g_fallback_mission, m);
      arm_reload();
      g_fallback_mission[0] = 0;
      piece_table_load(name, file);
      snprintf(text, sizeof text, "cs:L%08x", h);
      ok = send_text_to_clients(text);
    } else
      logf_("saves: '%s' is not a coop save of this host (no server copy): not loaded", name);
  }
  ipc->result = ok;
  MemoryBarrier();
  ipc->done_seq = s;
}

/* Helper::Thread::eManager event handler (vtable slot 1): the scene quant event comes here on the simulation
 * thread, after every script thread stepped: the point where the host's requests are run. */
typedef void (*MgrEventFn)(void *self, void *event);
static MgrEventFn g_mgr_event_orig;
static void on_mgr_event(void *self, void *event)
{
  g_mgr_event_orig(self, event);
  server_poll_ipc();
}

static void install_server_requests(void)
{
  BYTE *at = NULL;
  int n = scan(SIG_CMD_FACTORY_CALL, COUNT(SIG_CMD_FACTORY_CALL), &at);
  if (n != 1) { logf_("ERROR: saves: command factory signature matches %d", n); return; }
  g_cmd_factory = (CmdFactoryFn) call_target(at + 11);
  void **vt = find_vtable(".?AUeManager@Thread@Helper@@");
  if (vt == NULL || !replace_slot(vt, 1, (void *) on_mgr_event, (void **) &g_mgr_event_orig)) {
    logf_("ERROR: saves: script thread manager not hooked");
    return;
  }
  logf_("saves: command factory +0x%llx, requests run in the thread manager quant (+0x%llx)",
        (unsigned long long) ((BYTE *) g_cmd_factory - g_base), (unsigned long long) ((BYTE *) g_mgr_event_orig - g_base));
  HANDLE th = CreateThread(NULL, 0, ipc_open_thread, NULL, 0, NULL);
  if (th) CloseHandle(th);
}

#define AUTOSAVE_SLOTS 5
/* the host's "Autosave" option (Options > Game): "{autosave}" in the {game} block of the profile's options.set
 * (the server runs on the host's PC with the same profile) */
static int autosave_enabled(void)
{
  const char *p = strstr(g_save_prefix, "profiles/");
  wchar_t docs[MAX_PATH], path[MAX_PATH * 2];
  if (p == NULL || FAILED(SHGetFolderPathW(NULL, CSIDL_PERSONAL, NULL, 0, docs))) return 1;
  int k = swprintf(path, MAX_PATH * 2, L"%ls\\My Games\\gates of hell\\", docs);
  const char *end = strstr(p, "/save/");
  for (; *p && p < end && k < MAX_PATH * 2 - 20; p++) path[k++] = (wchar_t) (*p == '/' ? '\\' : (BYTE) *p);
  path[k] = 0;
  wcscat(path, L"\\options.set");
  FILE *f = _wfopen(path, L"r");
  if (f == NULL) return 1;
  char line[256];
  int on = 1;
  while (fgets(line, sizeof line, f)) {
    const char *a = strstr(line, "{autosave");
    if (a == NULL) continue;
    a += 9;
    while (*a == ' ' || *a == '\t') a++;
    on = !(*a == '0');
    break;
  }
  fclose(f);
  return on;
}

/* called by the stub at the start of eCmd_autosave::execute; returns 1 = handled (skip original) */
static int on_autosave_command(void *command)
{
  int net = in_network_game();
  DWORD tid = GetCurrentThreadId();
  logf_("autosave command: network %d, thread %lu (%s)", net, (unsigned long) tid,
        tid == g_main_tid ? "main thread" : "simulation thread");
  if (!net) return 0;                          /* single player: original behaviour */
  (void) command;
  if (strncmp(g_mission_path, "single/", 7) != 0) return 0;   /* not a coop mission (Conquest): the game's no-op */
  if (!g_replicate) return 1;                  /* clients run no mission script; the server tells them what to save */
  if (resumed_autosave()) return 1;
  if (!autosave_enabled()) { logf_("saves: mission autosave skipped (autosave is off in the host's options)"); return 1; }
  if (InterlockedExchange(&g_in_autosave, 1)) { logf_("checkpoint: nested autosave ignored"); return 1; }
  /* The command runs inside the quant on the thread that owns the simulation: saving here captures the
   * game state at a well-defined point of the command stream.  The clients then get "cs:S<id>" and save at the
   * same point of their own stream.  Like single player, the mission's autosaves rotate over 5 slots
   * ("coop_autosave1".."5" on the host), apart from the saves made in the menu. */
  static LONG slot;
  char name[32], file[32], text[16];
  snprintf(name, sizeof name, "coop_autosave%ld", (long) (InterlockedIncrement(&slot) - 1) % AUTOSAVE_SLOTS + 1);
  unsigned h = save_hash(name);
  snprintf(file, sizeof file, "coopsrv_%08x", h);
  logf_("saves: mission autosave '%s' (server copy '%s')", name, file);
  int thread_flags = thread_before_save();
  int ok = checkpoint_save_as(file);
  thread_after_save(thread_flags);
  snprintf(text, sizeof text, "cs:S%08x", h);
  if (ok) send_text_to_clients(text);
  InterlockedExchange(&g_in_autosave, 0);
  return 1;
}

/* Save::CreateSave: mov rcx,[rbp+0B0h]; call <write screenshot.jpg>; call ...; mov rcx,rax.
 * The dedicated server has no renderer: the screenshot writer dereferences a null pointer. */
static const int SIG_SAVE_SCREENSHOT[] = {
  0x48,0x8B,0x8D,0xB0,0x00,0x00,0x00,0xE8,W,W,W,W,0xE8,W,W,W,W,0x48,0x8B,0xC8 };

static void disable_save_screenshot(void)
{
  BYTE *at = NULL;
  int n = scan(SIG_SAVE_SCREENSHOT, COUNT(SIG_SAVE_SCREENSHOT), &at);
  static const BYTE NOP5[5] = { 0x0F, 0x1F, 0x44, 0x00, 0x00 };
  if (n == 1 && at[7] == 0xE8 && write_code(at + 7, NOP5, 5))
    logf_("checkpoint: save screenshot disabled (+0x%llx)", (unsigned long long) (at + 7 - g_base));
  else
    logf_("ERROR: checkpoint: save screenshot call not found (matches %d)", n);
}

/* Scene::eScreenShotView: on cmSC_SaveStateBegin (0x1011) it builds a texture from the save's
 * screenshot, which the server never wrote -> null dereference while loading the bitmap.
 *   mov r8d,[rdx+8]; mov rdi,rcx; sub r8d,1011h; je <create>; cmp r8d,1; jne <end>
 * With the je removed, 0x1011 falls to "cmp r8d,1; jne end" and is ignored; 0x1012 (end) finds no
 * texture and returns.
 * The event ids are renumbered between game versions (1.067: 0x1011 / 0x1012, 1.069: 0x1013 / 0x1014): the id
 * byte is a wildcard and the id in use is read from the instruction. */
static const int SIG_SCREENSHOT_VIEW[] = {
  0x44,0x8B,0x42,0x08,0x48,0x8B,0xF9,0x41,0x81,0xE8,W,0x10,0x00,0x00,0x74,W,0x41,0x83,0xF8,0x01,0x0F,0x85 };
static DWORD g_save_begin_event = 0x1011;   /* cmSC_SaveStateBegin; End = Begin + 1 */

static int find_screenshot_view(BYTE **at)
{
  int n = scan(SIG_SCREENSHOT_VIEW, COUNT(SIG_SCREENSHOT_VIEW), at);
  if (n == 1) {
    g_save_begin_event = *(DWORD *) (*at + 10);
    logf_("checkpoint: save state events 0x%lx / 0x%lx", (unsigned long) g_save_begin_event,
          (unsigned long) g_save_begin_event + 1);
  }
  return n;
}

static void disable_screenshot_view(void)
{
  BYTE *at = NULL;
  int n = find_screenshot_view(&at);
  static const BYTE NOP2[2] = { 0x66, 0x90 };
  if (n == 1 && at[14] == 0x74 && write_code(at + 14, NOP2, 2))
    logf_("checkpoint: screenshot view ignores save events (+0x%llx)", (unsigned long long) (at + 14 - g_base));
  else
    logf_("ERROR: checkpoint: screenshot view listener not found (matches %d)", n);
}

/* Client: the save screenshot (CreateSave -> 0xa67450 -> 0xa67da0) renders the scene with D3D on the calling
 * thread.  The game saves from the main thread; our checkpoint runs on the simulation thread, where that
 * rendering can block forever (seen on a friend's PC: simulation frozen inside CreateSave, every peer waiting).
 * During our checkpoints the screenshot is skipped and Scene::eScreenShotView (which loads it back on
 * cmSC_SaveStateBegin 0x1011 / End 0x1012) ignores the save events.  Single-player saves are unchanged. */
typedef void (*ShotFn)(void *rcx);
static ShotFn g_shot_orig;
static void *g_view_orig;
static volatile LONG g_shot_skipped;
/* The host's own saves get their screenshot as in single player: the writer runs on the main thread (posted to the
 * game window) while the simulation thread waits inside CreateSave.  If the main thread does not take the job
 * within 3 s it is cancelled and the save has no screenshot. */
static volatile LONG g_shot_state;      /* 0 idle, 1 posted, 2 running on the main thread, 3 done */
static void *volatile g_shot_arg;
static volatile LONG g_shot_written;    /* the current checkpoint has its screenshot */
static volatile LONG g_shot_wanted;     /* set by the host for its own named saves */
static int post_shot_job(void);
static void run_shot_job(void)          /* main thread */
{
  if (InterlockedCompareExchange(&g_shot_state, 2, 1) != 1) return;
  ULONGLONG t0 = GetTickCount64();
  g_shot_orig(g_shot_arg);
  logf_("checkpoint: save screenshot written on the main thread in %llu ms", (unsigned long long) (GetTickCount64() - t0));
  InterlockedExchange(&g_shot_state, 3);
}
static void save_screenshot_filter(void *rcx)
{
  if (g_full_scripts > 0) {
    if (g_shot_wanted && !g_is_server) {
      g_shot_arg = rcx;
      InterlockedExchange(&g_shot_state, 1);
      if (post_shot_job()) {
        ULONGLONG t0 = GetTickCount64();
        while (g_shot_state == 1 && GetTickCount64() - t0 < 3000) Sleep(1);
        if (InterlockedCompareExchange(&g_shot_state, 0, 1) == 1) logf_("checkpoint: main thread busy: save without screenshot");
        else {
          while (g_shot_state == 2) Sleep(1);
          g_shot_written = 1;
        }
      }
      InterlockedExchange(&g_shot_state, 0);
      return;
    }
    if (InterlockedIncrement(&g_shot_skipped) <= 3) logf_("checkpoint: save screenshot skipped (simulation thread)");
    return;
  }
  g_shot_orig(rcx);
}
static int screenshot_view_filter(void *self, void *event)
{
  (void) self;
  if (g_full_scripts <= 0 || g_shot_written) return 0;
  DWORD id = 0;
  safe_read((BYTE *) event + 8, &id, sizeof id);
  return id == g_save_begin_event || id == g_save_begin_event + 1;
}
static void install_save_render_skip(void)
{
  BYTE *at = NULL, *v = NULL;
  int n = scan(SIG_SAVE_SCREENSHOT, COUNT(SIG_SAVE_SCREENSHOT), &at);
  int m = find_screenshot_view(&v);
  static const BYTE view_prologue[6] = { 0x40, 0x57, 0x48, 0x83, 0xEC, 0x50 };   /* push rdi; sub rsp,50h */
  if (n != 1 || at[7] != 0xE8 || m != 1 || memcmp(v - 6, view_prologue, 6) != 0) {
    logf_("ERROR: checkpoint: screenshot sites not found (%d, %d): client checkpoints keep the screenshot", n, m);
    return;
  }
  if (!install_entry_hook(v - 6, 6, screenshot_view_filter, &g_view_orig, "checkpoint: screenshot view filter")) return;
  BYTE *call = at + 7;
  BYTE *stub = alloc_near_module(0x20);
  if (stub == NULL) { logf_("ERROR: checkpoint: no memory near the module"); return; }
  stub[0] = 0xFF; stub[1] = 0x25; *(INT32 *) (stub + 2) = 0; *(void **) (stub + 6) = (void *) save_screenshot_filter;
  FlushInstructionCache(GetCurrentProcess(), stub, 0x20);
  g_shot_orig = (ShotFn) (call + 5 + *(INT32 *) (call + 1));
  BYTE c[5] = { 0xE8, 0, 0, 0, 0 };
  *(INT32 *) (c + 1) = rel32(call + 5, stub);
  if (write_code(call, c, 5))
    logf_("checkpoint: save screenshot filtered at +0x%llx (skipped during coop checkpoints)", (unsigned long long) (call - g_base));
}

static int install_checkpoint(void)
{
  if (g_quant_control == NULL && !find_speed_globals()) return 0;
  BYTE *call_site = NULL;
  int n = scan(SIG_GC_SAVE_CALL, COUNT(SIG_GC_SAVE_CALL), &call_site);
  if (n != 1) { logf_("ERROR: checkpoint: save call signature matches %d (expected 1)", n); return 0; }
  g_save_manager_guard = (volatile LONG *) (call_site + 6 + *(INT32 *) (call_site + 2));
  g_save_manager = call_site + 29 + *(INT32 *) (call_site + 25);
  g_create_save = (CreateSaveFn) (call_site + 34 + *(INT32 *) (call_site + 30));
  g_scan_saves = (ScanSavesFn) find_function_using_string("Save::ScanSaves");
  if (g_scan_saves) logf_("saves: ScanSaves +0x%llx", (unsigned long long) ((BYTE *) g_scan_saves - g_base));
  else logf_("ERROR: saves: ScanSaves not found: saves of an earlier run cannot be loaded");
  {
    /* jg target = the game's init block: call _Init_thread_header; cmp; jne; lea rax,[vtable]; ...;
     * call atexit; lea rcx,[guard]; call _Init_thread_footer */
    BYTE *blk = call_site + 12 + *(INT32 *) (call_site + 8);
    if (blk[7] == 0xE8 && blk[0x19] == 0x48 && blk[0x1a] == 0x8D && blk[0x1b] == 0x05 && blk[0x4c] == 0xE8) {
      g_init_thread_header = (InitThreadFn) (blk + 12 + *(INT32 *) (blk + 8));
      g_save_manager_vtable = blk + 0x20 + *(INT32 *) (blk + 0x1c);
      g_init_thread_footer = (InitThreadFn) (blk + 0x51 + *(INT32 *) (blk + 0x4d));
    } else
      logf_("WARNING: checkpoint: save manager init block not recognised");
  }

  {
    BYTE *g = NULL;
    if (scan(SIG_EXEC_THREAD_GUARD, COUNT(SIG_EXEC_THREAD_GUARD), &g) == 1) {
      g_exec_thread = (void *volatile *) (g + 8 + *(INT32 *) (g + 3));
      logf_("checkpoint: script thread global at +0x%llx", (unsigned long long) ((BYTE *) g_exec_thread - g_base));
    } else
      logf_("WARNING: checkpoint: script thread global not found");
  }
  BYTE *fn = NULL;
  n = scan(SIG_AUTOSAVE_EXEC, COUNT(SIG_AUTOSAVE_EXEC), &fn);
  if (n != 1) { logf_("ERROR: checkpoint: autosave command signature matches %d (expected 1)", n); return 0; }
  BYTE *page = alloc_near_module(0x1000);
  if (page == NULL) { logf_("ERROR: checkpoint: no memory near the module"); return 0; }
  BYTE *cell = page + 0x80;
  *(void **) cell = (void *) on_autosave_command;
  BYTE *p = page;
  static const BYTE save_regs[] = { 0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x48, 0x83, 0xEC, 0x28 };
  memcpy(p, save_regs, sizeof save_regs); p += sizeof save_regs;     /* push rcx,rdx,r8,r9; sub rsp,28h */
  p[0] = 0xFF; p[1] = 0x15; *(INT32 *) (p + 2) = rel32(p + 6, cell); p += 6;   /* call [rip+cell] */
  static const BYTE restore_regs[] = { 0x48, 0x83, 0xC4, 0x28, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59,
                                       0x85, 0xC0, 0x74, 0x01, 0xC3 };   /* ...; test eax,eax; jz +1; ret */
  memcpy(p, restore_regs, sizeof restore_regs); p += sizeof restore_regs;
  memcpy(p, fn, 10); p += 10;                                         /* push rbp; lea rbp,[rsp-0E0h] */
  p[0] = 0xE9; *(INT32 *) (p + 1) = rel32(p + 5, fn + 10); p += 5;    /* jmp back */
  FlushInstructionCache(GetCurrentProcess(), page, 0x80);
  BYTE jmp[5] = { 0xE9, 0, 0, 0, 0 };
  *(INT32 *) (jmp + 1) = rel32(fn + 5, page);
  if (!write_code(fn, jmp, 5)) { logf_("ERROR: checkpoint: cannot patch the autosave command"); return 0; }
  logf_("checkpoint ready: autosave command +0x%llx, CreateSave +0x%llx, manager +0x%llx",
        (unsigned long long) (fn - g_base), (unsigned long long) ((BYTE *) g_create_save - g_base),
        (unsigned long long) (g_save_manager - g_base));
  return 1;
}


/* marker file (one per role and PC, in %TEMP%): line 1 = mission path, line 2 = checkpoint archive */
static void marker_path(wchar_t *out, size_t cap)
{
  DWORD n = GetTempPathW((DWORD) cap, out);
  if (n == 0 || n > cap - 64) { out[0] = 0; return; }
  wcscat(out, L"coop_checkpoint_reload_");
  size_t k = wcslen(out);
  for (const char *r = g_role; *r && k < cap - 8; r++) out[k++] = (wchar_t) *r;
  out[k] = 0;
  wcscat(out, L".txt");
}

/* ---- checkpoint reload: keep the human players' scene ids ----
 * The multiplayer players get the scene ids after the highest actor owner (eActor+0xda8).  A checkpoint holds the
 * humans' units, so each reload moved the humans up by the number of players (4,5 -> 6,7 -> 8,9, max 18) and the
 * mod's autoassign stopped finding their units.  At a normal start the DLL records the start id and the number of
 * players; while a checkpoint loads, owners above the start are mapped back to start + 1 + (id - start - 1) % n. */
static int g_players_base = -1, g_players_count = 0;   /* last normal start of g_players_mission */
static char g_players_mission[512];
static int g_remap_base = -1, g_remap_count = 0;       /* from the reload marker */
static volatile LONG g_remap_active;                   /* > 0 while our checkpoint is loaded */
static volatile LONG g_remapped;
static volatile LONG g_last_load_reload;               /* the current match was started from a checkpoint */
static volatile LONG g_alloc_logged;

static int on_owner_set(void *actor, void *pbyte)
{
  (void) actor;
  if (g_remap_active <= 0 || g_remap_base < 0 || g_remap_count <= 0) return 0;
  BYTE id = 0;
  if (!safe_read(pbyte, &id, 1)) return 0;
  if (id > g_remap_base && id < 0x12) {
    BYTE nid = (BYTE) (g_remap_base + 1 + (id - g_remap_base - 1) % g_remap_count);
    if (nid != id) {
      *(volatile BYTE *) pbyte = nid;
      if (InterlockedIncrement(&g_remapped) <= 4) logf_("RELOAD: actor owner %u -> %u", (unsigned) id, (unsigned) nid);
    }
  }
  return 0;
}

static void missions_record(const char *mission, int base, int count);
/* called inside the id allocation (r15d = highest actor owner, r12 = eGame): returns the start to use */
static int on_player_alloc(int start, BYTE *game)
{
  BYTE *first = NULL, *last = NULL;
  safe_read(game + 0x160, &first, sizeof first);
  safe_read(game + 0x168, &last, sizeof last);
  int n = (first && last >= first) ? (int) ((last - first) / 8) : 0;
  if (g_last_load_reload) {
    /* The humans' units in the save are owned by the ids they had (normal start: after g_remap_base), so the
     * highest owner is now a human: start the humans where they started, and every player owns their units again
     * (no reassignment needed, the same as loading a single-player save). */
    int want = (g_remap_base >= 0 && g_remap_base < start) ? g_remap_base : start;
    if (InterlockedIncrement(&g_alloc_logged) <= 2)
      logf_("RELOAD: player ids start after %d (highest unit owner %d, normal start after %d), %d players, %ld actor owners remapped",
            want, start, g_remap_base, n, (long) g_remapped);
    return want;
  } else {
    g_players_base = start;
    g_players_count = n;
    strcpy(g_players_mission, g_mission_path);
    missions_record(g_mission_path, start, n);
    if (InterlockedIncrement(&g_alloc_logged) <= 2)
      logf_("players: ids start after %d, %d players (normal start of '%s')", start, n, g_mission_path);
  }
  return start;
}

/* the players' ids of every mission started normally on this PC: "<save folder>\coop_missions.txt", lines
 * "<start> <count> <mission>" (for saves without metadata) */
static int missions_path(wchar_t *out, size_t cap)
{
  return meta_path("coop_missions", out, cap) && (wcscpy(out + wcslen(out) - wcslen(L".coopmeta"), L".txt"), 1);
}
static void missions_record(const char *mission, int base, int count)
{
  wchar_t path[MAX_PATH * 2], tmp[MAX_PATH * 2 + 8];
  if (mission[0] == 0 || base < 0 || count <= 0 || !missions_path(path, MAX_PATH * 2)) return;
  swprintf(tmp, MAX_PATH * 2 + 8, L"%ls.tmp", path);
  FILE *in = _wfopen(path, L"r"), *out = _wfopen(tmp, L"w");
  if (out == NULL) { if (in) fclose(in); return; }
  char line[600];
  int b, c, n;
  while (in && fgets(line, sizeof line, in)) {
    if (sscanf(line, "%d %d %n", &b, &c, &n) != 2) continue;
    char *m = line + n;
    m[strcspn(m, "\r\n")] = 0;
    if (_stricmp(m, mission) != 0) fprintf(out, "%d %d %s\n", b, c, m);
  }
  if (in) fclose(in);
  fprintf(out, "%d %d %s\n", base, count, mission);
  int ok = fflush(out) == 0;
  fclose(out);
  if (!ok || !MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) DeleteFileW(tmp);
}
static int missions_lookup(const char *mission, int *base, int *count)
{
  wchar_t path[MAX_PATH * 2];
  if (!missions_path(path, MAX_PATH * 2)) return 0;
  FILE *f = _wfopen(path, L"r");
  if (f == NULL) return 0;
  char line[600];
  int b, c, n, found = 0;
  while (!found && fgets(line, sizeof line, f)) {
    if (sscanf(line, "%d %d %n", &b, &c, &n) != 2) continue;
    char *m = line + n;
    m[strcspn(m, "\r\n")] = 0;
    if (_stricmp(m, mission) == 0 && b >= 0 && b < 0x12 && c > 0) { *base = b; *count = c; found = 1; }
  }
  fclose(f);
  return found;
}

/* metadata of a save just written by this peer: the current mission and its players' ids */
static const char *lobby_map_of(const char *mission);
static void save_meta_now(const char *file)
{
  int same = g_players_base >= 0 && _stricmp(g_players_mission, g_mission_path) == 0;
  write_meta(file, g_mission_path, same ? g_players_base : -1, same ? g_players_count : 0, lobby_map_of(g_mission_path));
}

/* actor owner setter (eActor vtable slot 58): mov [rsp+10h],rbx; push rdi; sub rsp,40h; movzx eax,byte [rdx];
 * mov rbx,rcx; lea rcx,[rsp+50h]; mov [rsp+50h],al; mov rdi,rdx; call; cmp byte [rbx+0DA8h],12h */
static const int SIG_OWNER_SET[] = {
  0x48,0x89,0x5C,0x24,0x10,0x57,0x48,0x83,0xEC,0x40,0x0F,0xB6,0x02,0x48,0x8B,0xD9,0x48,0x8D,0x4C,0x24,0x50,
  0x88,0x44,0x24,0x50,0x48,0x8B,0xFA,0xE8,-1,-1,-1,-1,0x80,0xBB,0xA8,0x0D,0x00,0x00,0x12 };
/* id allocation, after the highest-owner loop: mov rdi,[r12+150h]; mov rbx,[r12+148h]; mov [rsp+60h],r13;
 * lea r13,[r12+1A8h] */
static const int SIG_PLAYER_ALLOC[] = {
  0x49,0x8B,0xBC,0x24,0x50,0x01,0x00,0x00,0x49,0x8B,0x9C,0x24,0x48,0x01,0x00,0x00,0x4C,0x89,0x6C,0x24,0x60,
  0x4D,0x8D,0xAC,0x24,0xA8,0x01,0x00,0x00 };
static void *g_owner_set_orig;
static void install_player_ids(void)
{
  BYTE *os = NULL, *al = NULL;
  int n1 = scan(SIG_OWNER_SET, COUNT(SIG_OWNER_SET), &os);
  int n2 = scan(SIG_PLAYER_ALLOC, COUNT(SIG_PLAYER_ALLOC), &al);
  if (n1 != 1 || n2 != 1) { logf_("ERROR: player ids: owner setter %d, allocation %d matches: not installed", n1, n2); return; }
  BYTE *stub = alloc_near_module(0x80);
  if (stub == NULL) { logf_("ERROR: player ids: no memory near the module"); return; }
  BYTE *s = stub;
  static const BYTE pre[] = { 0x50, 0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53,  /* push rax..r11 */
                              0x48, 0x83, 0xEC, 0x28,                                          /* sub rsp,28h */
                              0x44, 0x89, 0xF9,                                                /* mov ecx,r15d */
                              0x4C, 0x89, 0xE2 };                                              /* mov rdx,r12 */
  memcpy(s, pre, sizeof pre); s += sizeof pre;
  BYTE *cell = stub + 0x70;
  *(void **) cell = (void *) on_player_alloc;
  s[0] = 0xFF; s[1] = 0x15; *(INT32 *) (s + 2) = rel32(s + 6, cell); s += 6;                 /* call [cell] */
  static const BYTE post[] = { 0x44, 0x8B, 0xF8,                                               /* mov r15d,eax */
                               0x48, 0x83, 0xC4, 0x28,
                               0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59, 0x58 };
  memcpy(s, post, sizeof post); s += sizeof post;
  memcpy(s, al, 8); s += 8;                                                                    /* mov rdi,[r12+150h] */
  s[0] = 0xE9; *(INT32 *) (s + 1) = rel32(s + 5, al + 8); s += 5;
  FlushInstructionCache(GetCurrentProcess(), stub, 0x80);
  if (!install_entry_hook(os, 5, on_owner_set, &g_owner_set_orig, "player ids: actor owner setter")) return;
  BYTE j[8] = { 0xE9, 0, 0, 0, 0, 0x0F, 0x1F, 0x00 };
  *(INT32 *) (j + 1) = rel32(al + 5, stub);
  if (write_code(al, j, 8))
    logf_("player ids: allocation hooked at +0x%llx", (unsigned long long) (al - g_base));
}

/* arm the reload of g_ckpt_archive for the mission of the save (its metadata; without one, the current mission) */
static char g_armed_mission[512];
static void arm_reload(void)
{
  if (g_ckpt_archive[0] == 0) { logf_("reload: no checkpoint in this session, nothing armed"); return; }
  char file[160], mission[512];
  int base = -1, count = 0;
  archive_file(g_ckpt_archive, file, sizeof file);
  if (!read_meta(file, mission, sizeof mission, &base, &count)) {
    if (g_fallback_mission[0]) {
      strcpy(mission, g_fallback_mission);
      logf_("reload: '%s' has no metadata: mission '%s' (from the host)", file, mission);
    } else if (g_mission_path[0] == 0) { logf_("reload: mission of '%s' unknown, nothing armed", file); return; }
    else {
      logf_("reload: '%s' has no metadata: assumed a save of the current mission", file);
      strcpy(mission, g_mission_path);
    }
  }
  if (base < 0 && g_players_base >= 0 && _stricmp(g_players_mission, mission) == 0) { base = g_players_base; count = g_players_count; }
  if (base < 0 && missions_lookup(mission, &base, &count)) logf_("reload: player ids of '%s' from the missions seen on this PC", mission);
  wchar_t mp[MAX_PATH];
  marker_path(mp, MAX_PATH);
  FILE *f = _wfopen(mp, L"w");
  if (f == NULL) { logf_("ERROR: reload: cannot write the marker"); return; }
  fprintf(f, "%s\n%s\n", mission, g_ckpt_archive);
  if (base >= 0) fprintf(f, "players %d %d\n", base, count);
  fclose(f);
  strcpy(g_armed_mission, mission);
  logf_("reload ARMED: next start of '%s' loads '%s' (player ids after %d, %d players)%s", mission, g_ckpt_archive,
        base, count, _stricmp(mission, g_mission_path) != 0 ? " - another mission" : "");
}

static int read_marker(char *mission, char *archive, size_t cap)
{
  wchar_t mp[MAX_PATH];
  marker_path(mp, MAX_PATH);
  /* an armed reload expires after 15 minutes (e.g. left behind by a crash) */
  WIN32_FILE_ATTRIBUTE_DATA fa;
  if (!GetFileAttributesExW(mp, GetFileExInfoStandard, &fa)) return 0;
  FILETIME now;
  GetSystemTimeAsFileTime(&now);
  ULONGLONG t_file = ((ULONGLONG) fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime;
  ULONGLONG t_now = ((ULONGLONG) now.dwHighDateTime << 32) | now.dwLowDateTime;
  if (t_now > t_file && t_now - t_file > 15ULL * 60 * 10000000) {
    logf_("reload marker older than 15 minutes: ignored and deleted");
    DeleteFileW(mp);
    return 0;
  }
  FILE *f = _wfopen(mp, L"r");
  if (f == NULL) return 0;
  int ok = fgets(mission, (int) cap, f) != NULL && fgets(archive, (int) cap, f) != NULL;
  char line[64];
  int b = -1, c = 0;
  if (ok && fgets(line, sizeof line, f) != NULL && sscanf(line, "players %d %d", &b, &c) == 2 && b >= 0 && b < 0x12 && c > 0) {
    g_remap_base = b; g_remap_count = c;
  } else { g_remap_base = -1; g_remap_count = 0; }
  fclose(f);
  if (!ok) return 0;
  mission[strcspn(mission, "\r\n")] = 0;
  archive[strcspn(archive, "\r\n")] = 0;
  return mission[0] && archive[0];
}

static void delete_marker(void)
{
  wchar_t mp[MAX_PATH];
  marker_path(mp, MAX_PATH);
  DeleteFileW(mp);
}

/* eCmd_achievement::execute: {"achievement" {nation "cs:S<id>" / "cs:L<id>"}} (std::string at +0x18) is a save /
 * load request of the server; the clients run it instead of the achievement (a network game unlocks nothing). */
static int g_is_server;
static void *g_achievement_orig;
static char g_pending_save[128], g_pending_load[128];   /* host: names chosen in its menu */
static BoolFn g_patch_is_network;   /* client: is_network_session (set by install_mission_patch) */
static int client_is_host(void);
static void refresh_save_list(void);

/* client: "cs:S<id>" = save now, "cs:L<id>" = reload from save <id>.  The host names its file as chosen in the
 * menu, the other players "c_<id>" (id = hash of the name, so saving again under the same name overwrites). */
static void client_save_request(const char *text)
{
  unsigned h = (unsigned) strtoul(text + 4, NULL, 16);
  char file[160];
  if (text[3] == 'S') {
    int named = 0;
    if (client_is_host()) {
      if (g_pending_save[0] && save_hash(g_pending_save) == h) { strcpy(file, g_pending_save); named = 1; }
      for (int k = 1; !named && k <= 5; k++) {
        snprintf(file, sizeof file, "coop_autosave%d", k);
        named = save_hash(file) == h;
      }
    }
    if (!named) snprintf(file, sizeof file, "coopcli_%08x", h);
    logf_("saves: save request %08x -> '%s'", h, file);
    g_shot_wanted = named;
    int saved = checkpoint_save_as(file);
    g_shot_wanted = 0;
    if (saved && named) {
      registry_add(file);
      refresh_save_list();
    }
  } else if (text[3] == 'L') {
    if (g_pending_load[0] && save_hash(g_pending_load) == h) strcpy(file, g_pending_load);
    else snprintf(file, sizeof file, "coopcli_%08x", h);
    if (g_save_prefix[0] == 0) { logf_("ERROR: saves: load request %08x: save folder unknown", h); return; }
    char archive[512];
    snprintf(archive, sizeof archive, "%s%s/", g_save_prefix, file);
    logf_("saves: load request %08x -> '%s'", h, archive);
    scan_saves();
    if (!save_file_exists(archive)) { logf_("ERROR: saves: this PC has no copy of save %08x", h); return; }
    strcpy(g_ckpt_archive, archive);
    if (client_is_host() && g_switch_map[0]) {
      char m[300];
      strcpy(m, g_switch_map);
      char *colon = strrchr(m, ':');
      if (colon && strchr(m, '/') && colon > strrchr(m, '/')) *colon = 0;
      strcpy(g_fallback_mission, m);
    }
    arm_reload();
    g_fallback_mission[0] = 0;
    if (client_is_host()) auto_restart_request();
  }
}

static int on_achievement(void *command, void *unused)
{
  (void) unused;
  char name[64];
  msvc_cstr((const MsvcString *) ((BYTE *) command + 0x18), name, sizeof name);
  if (!g_is_server && strncmp(name, "cs:", 3) == 0 && (name[3] == 'S' || name[3] == 'L')) {
    client_save_request(name);
    return 1;
  }
  return 0;
}

/* Scene loader (client 0xa683a0 / server 0x87bc90): load(scene, paths).  paths == NULL = normal mission
 * start (paths derived from the mission at scene+0x18).  When a reload is armed for that mission, the
 * paths are built from the checkpoint archive exactly as "load game" does (builder 0xa6a610). */
typedef void (*LoaderFn)(void *scene, void *paths);
typedef void (*PathBuilderFn)(void *scene, void *paths, const MsvcString *archive);
static LoaderFn g_loader_orig;
static PathBuilderFn g_path_builder;
static volatile BYTE *g_vars_load_flag;   /* see SIG_VARS_READER */

/* Trigger (de)serializer (server 0x7aa1a0).  On the dedicated server scripts are serialized in the
 * "state only" mode (SDL context +0x170 = 4 or 5): trigger actions are not written, so a reloaded
 * checkpoint has triggers that fire and do nothing.  While our checkpoint is written or loaded the
 * mode is temporarily set to 1 (the game only tests ==0, ==4 and 4..5), i.e. full serialization. */
typedef void *(*CtxGetterFn)(void);
typedef void (*TriggerSerFn)(void *trigger);
static CtxGetterFn g_sdl_context;
static TriggerSerFn g_trigger_ser_orig;

static int on_trigger_serialize(void *trigger, void *unused)
{
  (void) unused;
  (void) trigger;
  if (g_full_scripts <= 0 || g_sdl_context == NULL) return 0;
  BYTE *ctx = (BYTE *) g_sdl_context();
  if (ctx == NULL) return 0;
  InterlockedIncrement(&g_full_forced);
  /* ctx+0x170 is a 32-bit flag word: low byte = mode (4/5 = "state only" on the dedicated server),
   * bit 17 = really write sub-objects such as trigger actions (SDL field writer 0x20b3f0).  The
   * context is a temporary object of the save / load itself: nothing to restore afterwards. */
  DWORD flags = *(volatile DWORD *) (ctx + 0x170);
  if (InterlockedExchange(&g_ctx_logged, 1) == 0)
    logf_("%s: SDL context flags 0x%08lx", g_is_server ? "server" : "client", (unsigned long) flags);
  if (!g_is_server || g_force_flags == 0) return 0;
  BYTE mode = (BYTE) flags;
  DWORD want = flags | 0x20000;
  if (mode == 4 || mode == 5) want = (want & ~0xFFUL) | 1;
  if (want != flags) *(volatile DWORD *) (ctx + 0x170) = want;
  return 0;
}
static const int SIG_TRIGGER_SER[] = {
  0x48,0x89,0x5C,0x24,0x08,0x55,0x48,0x8B,0xEC,0x48,0x83,0xEC,0x60,0x83,0x3D,W,W,W,W,0x01,0x48,0x8B,0xD9,0x0F,0x84 };
/* TLS getter: mov ecx,[tls_index]; mov rax,gs:[58h]; mov edx,<slot>; mov rax,[rax+rcx*8]; mov rax,[rax+rdx]; ret.
 * Three such getters exist; the SDL context slot is 0x40b0 in 1.067 and 0x42f8 in 1.069. */
static const int SIG_SDL_CONTEXT[] = {
  0x8B,0x0D,W,W,W,W,0x65,0x48,0x8B,0x04,0x25,0x58,0x00,0x00,0x00,0xBA,W,W,0x00,0x00,0x48,0x8B,0x04,0xC8,0x48,0x8B,0x04,0x02,0xC3 };
static const DWORD SDL_CONTEXT_SLOTS[] = { 0x40b0, 0x42f8 };

static BYTE *find_sdl_context_getter(void)
{
  BYTE *from = g_text;
  SIZE_T left = g_text_size;
  for (int k = 0; k < 8; k++) {
    BYTE *at = NULL;
    if (scan_in(from, left, SIG_SDL_CONTEXT, COUNT(SIG_SDL_CONTEXT), &at) == 0) break;
    DWORD slot = *(DWORD *) (at + 16);
    for (size_t i = 0; i < COUNT(SDL_CONTEXT_SLOTS); i++)
      if (slot == SDL_CONTEXT_SLOTS[i]) return at;
    left -= (SIZE_T) (at + 1 - from);
    from = at + 1;
  }
  return NULL;
}

/* Server quant scheduler (Multiplayer::eQuantServerJob) start: resets the last scheduled quant
 * (+0x40) to 0.  After a reload it must start from the checkpoint time instead. */
static volatile INT32 g_master_start = -1;
typedef void (*SchedulerStartFn)(void *job);
static SchedulerStartFn g_scheduler_start_orig;
static int on_scheduler_start(void *job, void *unused)
{
  (void) unused;
  g_scheduler_start_orig(job);
  INT32 start = g_master_start;
  if (start > 0) {
    *(volatile INT32 *) ((BYTE *) job + 0x40) = start;
    logf_("RELOAD: master quant scheduler starts at %d", (int) start);
  } else
    logf_("master quant scheduler started at 0");
  g_master_start = -1;
  return 1;
}
static const int SIG_SCHEDULER_START[] = {
  0x48,0x89,0x5C,0x24,0x10,0x57,0x48,0x83,0xEC,0x20,0x66,0xC7,0x41,0x21,0x00,0x00,0x33,0xC0,0x48,0x89,
  0x41,0x30,0x48,0x8B,0xF9,0x89,0x41,0x40,0xC6,0x41,0x20,0x01 };
/* 1.069: the state flags at +0x20 are set with one dword store; +0x40..+0x4c are unchanged */
static const int SIG_SCHEDULER_START_1069[] = {
  0x48,0x89,0x5C,0x24,0x10,0x57,0x48,0x83,0xEC,0x20,0xC7,0x41,0x20,0x01,0x00,0x00,0x00,0x33,0xC0,0x48,0x89,
  0x41,0x30,0x48,0x8B,0xF9,0x89,0x41,0x40,0x48,0xC7,0x41,0x38,0x00,0x00,0x80,0x3F,0xC7,0x41,0x44,0x32,0x00,0x00,0x00 };

static int on_scene_load(void *scene, void *paths)
{
  if (paths != NULL) { g_last_load_reload = 0; return 0; }   /* load game / editor: untouched */
  char mission[512];
  msvc_cstr((const MsvcString *) ((BYTE *) scene + 0x18), mission, sizeof mission);
  logf_("scene load: mission '%s'", mission);
  if (mission[0] == 0) return 0;
  strcpy(g_mission_path, mission);
  g_ckpt_archive[0] = 0;                                /* a new level instance: no checkpoint yet */
  char want[512], archive[512];
  int armed = read_marker(want, archive, sizeof want);
  if (armed && _stricmp(want, mission) != 0) { logf_("reload armed for '%s': not this mission", want); armed = 0; }
  if (armed && !save_file_exists(archive)) {
    logf_("reload armed with '%s', which no longer exists: normal start", archive);
    delete_marker();
    armed = 0;
  }
  if (!armed) {
    /* normal mission start: run it here only to log the quant clock it leaves (reference for reloads) */
    g_last_load_reload = 0; g_alloc_logged = 0;
    free(g_resume); g_resume = NULL; g_resume_n = 0;
    g_loader_orig(scene, NULL);
    INT32 clock = -1;
    if (g_quant_control) safe_read(g_quant_control + 0x48, &clock, sizeof clock);
    logf_("scene loaded normally; quant clock %d", (int) clock);
    g_master_start = -1;
    return 1;
  }
  delete_marker();
  /* paths block as built by "load from save": six path objects/strings and a flag byte */
  __attribute__((aligned(16))) BYTE block[0x100];
  memset(block, 0, sizeof block);
  static const int strs[] = { 0x00, 0x28, 0x50, 0x78, 0xA0, 0xC0 };
  for (int i = 0; i < 6; i++) *(unsigned long long *) (block + strs[i] + 0x18) = 15;
  MsvcString arch;
  memset(&arch, 0, sizeof arch);
  size_t len = strlen(archive);
  if (len <= 15) { memcpy(arch.u.buf, archive, len + 1); arch.cap = 15; }
  else {
    char *heap = (char *) malloc(len + 1);               /* only read by the game; leaked on purpose */
    if (heap == NULL) return 0;
    memcpy(heap, archive, len + 1);
    arch.u.ptr = heap;
    arch.cap = len;
  }
  arch.size = len;
  g_path_builder(scene, block, &arch);
  char m[256];
  logf_("RELOAD: loading checkpoint '%s' (map file '%s')", archive, msvc_cstr((MsvcString *) block, m, sizeof m));
  strcpy(g_ckpt_archive, archive);
  /* The checkpoint restores the scene quant clock ({Quant {scenequant N}}, eQuantControl+0x48), but the
   * multiplayer layer numbers the quants of the new match from its own start: the clients then drop the
   * server's commands as "late" (msgQuant << curQuant).  Every peer puts the clock back. */
  /* The checkpoint restores the scene clock (entity timers are absolute, so it must stay), while the
   * multiplayer master numbers the quants of the new match from 0.  Every peer sets its clock to the same
   * value (the server's checkpoint time, a client saves exactly one quant = 20 ms later, rounded down to a
   * whole second) and the server starts its quant scheduler there (see on_scheduler_start). */
  INT32 clock_before = 0, clock_after = 0;
  if (g_quant_control) safe_read(g_quant_control + 0x48, &clock_before, sizeof clock_before);
  LONG forced0 = g_full_forced;
  InterlockedIncrement(&g_full_scripts);
  g_last_load_reload = 1; g_alloc_logged = 0; g_remapped = 0;
  if (g_remap_base < 0) logf_("RELOAD: player ids of the normal start unknown: owners not remapped");
  else { g_players_base = g_remap_base; g_players_count = g_remap_count; strcpy(g_players_mission, mission); }
  InterlockedIncrement(&g_remap_active);
  g_busy_tid = GetCurrentThreadId(); g_busy_what = "checkpoint load"; g_busy_since = GetTickCount64();
  BYTE vars_flag = 0;
  if (g_vars_load_flag) { vars_flag = *g_vars_load_flag; *g_vars_load_flag = 1; }   /* as "load from save" */
  g_loader_orig(scene, block);
  if (g_vars_load_flag) *g_vars_load_flag = vars_flag;
  else logf_("RELOAD: script variables flag unknown: the mission variables were not read");
  InterlockedDecrement(&g_remap_active);
  if (g_is_server) {
    logf_("RELOAD: building pieces: %ld ids restored, %ld already right, %ld holders moved, %ld not in the host's save (%d links read)",
          (long) g_piece_fixed, (long) g_piece_same, (long) g_piece_moved, (long) g_piece_missing, g_piece_n);
    piece_table_free();
  }
  logf_("RELOAD: %ld actor owners remapped (ids after %d, %d players)", (long) g_remapped, g_remap_base, g_remap_count);
  g_busy_since = 0;
  InterlockedDecrement(&g_full_scripts);
  g_ctx_logged = 0;
  if (g_full_forced != forced0) logf_("RELOAD: %ld triggers deserialized", (long) (g_full_forced - forced0));
  if (g_is_server) threads_after_load();
  if (g_quant_control) {
    safe_read(g_quant_control + 0x48, &clock_after, sizeof clock_after);
    /* a client saved exactly one quant (20 ms) after the server: every peer goes back to the server's own time */
    INT32 base = clock_after - (g_is_server ? 0 : 20);
    if (base < 0) base = 0;
    *(volatile INT32 *) (g_quant_control + 0x48) = base;
    g_master_start = base;
    logf_("RELOAD: checkpoint loaded; quant clock %d before, %d after load, set to %d", (int) clock_before,
          (int) clock_after, (int) base);
  }
  return 1;
}

/* load-from-save: lea r8,[rbp+..]; lea rdx,[rsp+20h]; mov rcx,rbx; call <path builder>;
 *                 lea rdx,[rsp+20h]; mov rcx,rbx; call <scene loader> */
static const int SIG_LOAD_FROM_SAVE[] = {
  0x4C,0x8D,0x45,W,0x48,0x8D,0x54,0x24,0x20,0x48,0x8B,0xCB,0xE8,W,W,W,W,
  0x48,0x8D,0x54,0x24,0x20,0x48,0x8B,0xCB,0xE8 };
/* "Load from save" sets a global byte around the scene loader (server 1.069 0x1210046, client 0x15c8b66);
 * the reader of the mission's {vars} block (Helpers) only reads each {value} while it is 1, otherwise
 * every script variable keeps its default 0.  A reload goes through the mission start instead, so the
 * byte must be set here too, or the server loses the variables of its checkpoint (skirmish doctrine and
 * menus: only the signaller left in the reinforcements; Arnhem: zones/pressure counters reset).
 * Reader: movzx eax,byte [flag]; mov rdx,r14; neg al; sbb ecx,ecx; xor r8d,r8d; and ecx,2; mov [mode],ecx */
static const int SIG_VARS_READER[] = {
  0x0F,0xB6,0x05,W,W,W,W,0x49,0x8B,0xD6,0xF6,0xD8,0x1B,0xC9,0x45,0x33,0xC0,0x83,0xE1,0x02,0x89,0x0D };
static const int SIG_ACHIEVEMENT_EXEC[] = {
  0x48,0x8B,0xC4,0x48,0x89,0x70,0x20,0x55,0x48,0x8D,0x68,0xD8,0x48,0x81,0xEC,0x20,0x01,0x00,0x00,
  0x83,0x79,0x10,0xFF,0x48,0x8B,0xF1,0x0F,0x84 };

/* The id -> entity map (std::map at a global, key entity+0xc0).  Two places erase an entity's key without checking
 * that the key is the entity's: unregistration (Scene::eEntityRegistrator, "register:entity", client 1.069 0xa7ecc0)
 * and the re-key that gives an entity a new id (0xa7ef80: erase the old key, then map[new id] = entity).
 * Root cause of the missing ids after a load, client only: while map.scn loads, the entity deserializer (0xaaa80)
 * re-keys every entity to its saved id.  On the client some entities first get a provisional id that is the saved
 * id of another entity: gh2_pc04 is re-keyed to 215, overwriting medst_pc01's key 215; then medst_pc01 is re-keyed
 * to its own saved id and erases key 215, which is now gh2_pc04's.  gh2_pc04 is then missing from the map, and its
 * unregistration erases end() (the map's head node): heap corruption (c0000374) when the match is left.
 * The erase calls go to a stub that erases only a key that belongs to the entity (node != head and node value ==
 * the entity, rdi at both sites); otherwise erase + delete are skipped. */
static volatile LONG g_unreg_missing = 0, g_unreg_foreign = 0;
static BYTE *entity_map_find(DWORD id);
static const char *entity_label(BYTE *e, char *buf, size_t cap);
static void on_unregister_missing(UINT32 id, BYTE *entity)
{
  BYTE *owner = entity_map_find(id);
  volatile LONG *cnt = owner ? &g_unreg_foreign : &g_unreg_missing;
  LONG n = InterlockedIncrement(cnt);
  if (n <= 5 || (n & (n - 1)) == 0) {
    char a[200], b[200];
    if (owner)
      logf_("entity map: key %u belongs to %s, not to %s: kept [#%ld]", id, entity_label(owner, b, sizeof b),
            entity_label(entity, a, sizeof a), (long) n);
    else
      logf_("entity map: %s (id %u) is not in the map: nothing erased [#%ld]", entity_label(entity, a, sizeof a), id, (long) n);
  }
}
/* cmp byte [rdx+19h],0; jne; cmp ebx,[rdx+20h]; jae; mov rdx,rcx; lea rcx,[map]; call erase;
 * mov edx,30h; mov rcx,rax; call delete */
static const int SIG_UNREGISTER_ERASE[] = {
  0x80,0x7A,0x19,0x00,0x75,0x05,0x3B,0x5A,0x20,0x73,0x03,0x48,0x8B,0xD1,0x48,0x8D,0x0D,W,W,W,W,
  0xE8,W,W,W,W,0xBA,0x30,0x00,0x00,0x00,0x48,0x8B,0xC8,0xE8 };
static BYTE **g_entity_map;            /* std::map<id, entity *>: head node pointer */
static BYTE *entity_map_find(DWORD id)  /* value or NULL */
{
  if (g_entity_map == NULL) return NULL;
  BYTE *head = *g_entity_map, *node = NULL, *best = head;
  if (head == NULL || !safe_read(head + 8, &node, sizeof node)) return NULL;
  for (int guard = 0; guard < 64 && node; guard++) {
    BYTE isnil = 1;
    DWORD key = 0;
    if (!safe_read(node + 0x19, &isnil, 1) || isnil) break;
    safe_read(node + 0x20, &key, 4);
    if (key < id) safe_read(node + 0x10, &node, sizeof node);
    else { best = node; safe_read(node, &node, sizeof node); }
  }
  DWORD k = 0;
  BYTE *val = NULL;
  if (best == head || !safe_read(best + 0x20, &k, 4) || k != id) return NULL;
  safe_read(best + 0x28, &val, sizeof val);
  return val;
}
static const char *entity_label(BYTE *e, char *buf, size_t cap)
{
  char cls[80], str[96];
  str[0] = 0;
  for (int off = 8; off < 0x200 && !str[0]; off += 8) {
    MsvcString t;
    if (!safe_read(e + off, &t, sizeof t) || t.size < 3 || t.size > 90 || t.cap < t.size || t.cap > 0x1000) continue;
    msvc_cstr((const MsvcString *) (e + off), str, sizeof str);
    if (strlen(str) != t.size) str[0] = 0;
  }
  snprintf(buf, cap, "%s '%s'", rtti_name_of(e, cls, sizeof cls), str);
  return buf;
}
/* Client, after a coop load: an entity that gets a network id (eEntityAssignIdCommand, re-key 0xa7ef80: erase the
 * old key, map[new id] = entity) while a local entity still holds that id.  The holder would lose its key and the
 * two would be mixed up (the building pieces were the big case: fixed at the source on the server, see "building
 * pieces" below; this stays as a safety net).  Before the new entity takes the id, the holder moves to a fresh local
 * id from the allocator range of the entity's provisional id, through the same re-key; the building pieces are
 * linked by pointer (eGameEntityPlacer slots), so nothing else refers to the old id. */
typedef void *(*RegistryFn)(void);
typedef void (*RekeyFn)(void *entity, DWORD *id, WORD *word);
typedef char (*UidAllocFn)(void *pool, int *index);
static RegistryFn g_uid_registry;
static UidAllocFn g_uid_alloc;
static RekeyFn g_rekey_orig;
static volatile LONG g_id_moves, g_id_move_fail;
static void rekey_entity(BYTE *o, DWORD id)
{
  BYTE of = 0;
  WORD word = 0;
  safe_read(o + 0x30, &of, 1);
  if (of & 2) safe_read(o + 0xdaa, &word, 2);           /* unchanged: its second registration stays as it is */
  g_rekey_orig(o, &id, &word);
}
/* a free id from the allocator range that holds `around` (registry ranges +0x10/+0x58/+0xa0/+0xe8:
 * {count, ?, base, pool}; the game's default is +0x58); 0 if none */
static DWORD fresh_entity_id(DWORD around)
{
  BYTE *reg = g_uid_registry ? (BYTE *) g_uid_registry() : NULL, *range = NULL;
  static const int ranges[] = { 0x10, 0x58, 0xa0, 0xe8 };
  for (int i = 0; reg && i < 4 && range == NULL; i++) {
    DWORD cnt = 0, base = 0;
    if (safe_read(reg + ranges[i], &cnt, 4) && safe_read(reg + ranges[i] + 8, &base, 4) && cnt != 0 &&
        (INT32) around >= (INT32) base && (INT32) around < (INT32) (base + cnt))
      range = reg + ranges[i];
  }
  if (range == NULL && reg) range = reg + 0x58;
  DWORD base = 0;
  BYTE *pool = NULL;
  int index = -1;
  if (range == NULL || !safe_read(range + 8, &base, 4) || !safe_read(range + 0x10, &pool, sizeof pool) || pool == NULL ||
      !g_uid_alloc(pool, &index) || index < 0)
    return 0;
  return base + (DWORD) index;
}
static int on_entity_rekey(void *ev, void *pid)
{
  if (g_is_server || !g_last_load_reload || g_remap_active > 0 || g_uid_registry == NULL || g_uid_alloc == NULL) return 0;
  BYTE *e = (BYTE *) ev;
  DWORD want = 0, cur = 0;
  BYTE ef = 0;
  if (e == NULL || !safe_read(pid, &want, 4) || !safe_read(e + 0x30, &ef, 1) || !(ef & 1) || !safe_read(e + 0xc0, &cur, 4)) return 0;
  if (want == cur) return 0;
  BYTE *o = entity_map_find(want);
  if (o == NULL || o == e) return 0;
  BYTE of = 0;
  DWORD oid = 0;
  if (!safe_read(o + 0x30, &of, 1) || !(of & 1) || !safe_read(o + 0xc0, &oid, 4) || oid != want) return 0;
  char a[200], b[200];
  DWORD fresh = fresh_entity_id(cur);     /* from the allocator range of the entity's provisional id */
  if (fresh == 0) {
    if (InterlockedIncrement(&g_id_move_fail) <= 5)
      logf_("ERROR: entity ids: no free local id for %s (id %lu, wanted by %s)", entity_label(o, b, sizeof b),
            (unsigned long) want, entity_label(e, a, sizeof a));
    return 0;
  }
  rekey_entity(o, fresh);
  LONG n = InterlockedIncrement(&g_id_moves);
  if (n <= 5 || (n & (n - 1)) == 0)
    logf_("entity ids: %s moved from id %lu to %lu for %s [#%ld]", entity_label(o, b, sizeof b), (unsigned long) want,
          (unsigned long) fresh, entity_label(e, a, sizeof a), (long) n);
  return 0;
}
/* the re-key: mov [rsp+10h],rbx; mov [rsp+18h],rbp; mov [rsp+20h],rsi; push rdi; push r14; push r15; sub rsp,40h;
 * mov r14,r8; mov r15,rdx; mov rdi,rcx; call <id registry> */
static const int SIG_REKEY[] = {
  0x48,0x89,0x5C,0x24,0x10,0x48,0x89,0x6C,0x24,0x18,0x48,0x89,0x74,0x24,0x20,0x57,
  0x41,0x56,0x41,0x57,0x48,0x83,0xEC,0x40,0x4D,0x8B,0xF0,0x4C,0x8B,0xFA,0x48,0x8B,0xF9,0xE8 };
/* eUIDManager allocation: mov dword [rdx],-1; mov r9,rdx; xor edx,edx; xor r8d,r8d; jmp */
static const int SIG_UID_ALLOC[] = { 0xC7,0x02,0xFF,0xFF,0xFF,0xFF,0x4C,0x8B,0xCA,0x33,0xD2,0x45,0x33,0xC0,0xE9 };
typedef char (*UidMarkFn)(void *pool, int index);
static UidMarkFn g_uid_mark;
static void *g_uid_alloc_hook_orig;
static volatile LONG g_piece_reserved;
static int on_uid_alloc_server(void *pool, void *out);
static void install_entity_id_moves(void)
{
  BYTE *rk = NULL, *ua = NULL;
  int n1 = scan(SIG_REKEY, COUNT(SIG_REKEY), &rk), n2 = scan(SIG_UID_ALLOC, COUNT(SIG_UID_ALLOC), &ua);
  if (n1 != 1 || n2 != 1) { logf_("ERROR: entity ids: re-key %d / id allocator %d matches: debris id fix off", n1, n2); return; }
  g_uid_registry = (RegistryFn) call_target(rk + 33);
  g_uid_alloc = (UidAllocFn) ua;
  if (g_is_server) {
    g_rekey_orig = (RekeyFn) rk;
    static const int SIG_UID_MARK[] = {
      0x4C,0x8B,0xC9,0x44,0x8B,0xC2,0x49,0xC1,0xE8,0x05,0x8B,0xCA,0x41,0xBB,0x01,0x00,0x00,0x00,0x45,0x8B,0xD3,0x49,0x8B,0x41,0x10 };
    BYTE *um = NULL;
    int k = scan(SIG_UID_MARK, COUNT(SIG_UID_MARK), &um);
    if (k == 1) {
      g_uid_mark = (UidMarkFn) um;
      install_entry_hook(ua, 6, on_uid_alloc_server, &g_uid_alloc_hook_orig, "pieces: network id allocation");
    } else logf_("ERROR: pieces: id mark %d matches: piece ids not reserved", k);
  }
  else install_entry_hook(rk, 5, on_entity_rekey, (void **) &g_rekey_orig, "entity ids: re-key");
}

/* ---- the building pieces' ids of a loaded match (server) ----
 * The buildings' debris pieces (fh1_pc02, fm03dt_pc07...) are map entities linked to their building
 * ({Link <piece id> {<building id> "<point>"}} in map.scn).  The server does not write them in its saves, so after a
 * load its buildings create them again with new ids, while every client loads them with the map's ids: a command of
 * the server for its piece 20 (a farm wall's) then moves the client's entity 20 (a house's piece).  The server reads
 * the host's save (same PC) and, while the load links each piece, gives it back the id it has there; an entity
 * holding that id gets a fresh one. */
typedef struct { const BYTE *in; size_t inlen, pos; unsigned bitbuf, bitcnt; BYTE *out; size_t outcap, outlen; } Inflate;
typedef struct { short count[16]; short symbol[288]; } Huffman;
static int inf_bits(Inflate *z, unsigned n, unsigned *v)
{
  while (z->bitcnt < n) {
    if (z->pos >= z->inlen) return 0;
    z->bitbuf |= (unsigned) z->in[z->pos++] << z->bitcnt;
    z->bitcnt += 8;
  }
  *v = z->bitbuf & ((1u << n) - 1);
  z->bitbuf >>= n;
  z->bitcnt -= n;
  return 1;
}
static void huff_build(Huffman *h, const BYTE *len, int n)
{
  short offs[16];
  memset(h->count, 0, sizeof h->count);
  for (int i = 0; i < n; i++) h->count[len[i]]++;
  h->count[0] = 0;
  offs[1] = 0;
  for (int i = 1; i < 15; i++) offs[i + 1] = (short) (offs[i] + h->count[i]);
  for (int i = 0; i < n; i++) if (len[i]) h->symbol[offs[len[i]]++] = (short) i;
}
static int huff_decode(Inflate *z, const Huffman *h)
{
  int code = 0, first = 0, index = 0;
  for (int len = 1; len <= 15; len++) {
    unsigned b;
    if (!inf_bits(z, 1, &b)) return -1;
    code |= (int) b;
    int count = h->count[len];
    if (code - count < first) return h->symbol[index + (code - first)];
    index += count; first += count; first <<= 1; code <<= 1;
  }
  return -1;
}
static int inf_codes(Inflate *z, const Huffman *lc, const Huffman *dc)
{
  static const short LBASE[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
  static const short LEXT[29] = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
  static const short DBASE[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,
                                   6145,8193,12289,16385,24577 };
  static const short DEXT[30] = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };
  for (;;) {
    int sym = huff_decode(z, lc);
    if (sym < 0) return 0;
    if (sym < 256) {
      if (z->outlen >= z->outcap) return 0;
      z->out[z->outlen++] = (BYTE) sym;
    } else if (sym == 256) return 1;
    else {
      sym -= 257;
      if (sym >= 29) return 0;
      unsigned e;
      if (!inf_bits(z, LEXT[sym], &e)) return 0;
      size_t len = (size_t) LBASE[sym] + e;
      int ds = huff_decode(z, dc);
      if (ds < 0 || ds >= 30 || !inf_bits(z, DEXT[ds], &e)) return 0;
      size_t dist = (size_t) DBASE[ds] + e;
      if (dist > z->outlen || z->outlen + len > z->outcap) return 0;
      for (size_t i = 0; i < len; i++, z->outlen++) z->out[z->outlen] = z->out[z->outlen - dist];
    }
  }
}
static int inflate_raw(Inflate *z)
{
  static Huffman lc, dc;                 /* simulation thread only */
  unsigned last, type;
  do {
    if (!inf_bits(z, 1, &last) || !inf_bits(z, 2, &type)) return 0;
    if (type == 0) {
      z->bitbuf = 0; z->bitcnt = 0;
      if (z->pos + 4 > z->inlen) return 0;
      size_t len = z->in[z->pos] | (z->in[z->pos + 1] << 8);
      z->pos += 4;
      if (z->pos + len > z->inlen || z->outlen + len > z->outcap) return 0;
      memcpy(z->out + z->outlen, z->in + z->pos, len);
      z->pos += len; z->outlen += len;
    } else if (type == 1) {
      BYTE l[318];
      int i = 0;
      for (; i < 144; i++) l[i] = 8;
      for (; i < 256; i++) l[i] = 9;
      for (; i < 280; i++) l[i] = 7;
      for (; i < 288; i++) l[i] = 8;
      huff_build(&lc, l, 288);
      for (i = 0; i < 30; i++) l[i] = 5;
      huff_build(&dc, l, 30);
      if (!inf_codes(z, &lc, &dc)) return 0;
    } else if (type == 2) {
      static const BYTE ORD[19] = { 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15 };
      unsigned hlit, hdist, hclen, v;
      if (!inf_bits(z, 5, &hlit) || !inf_bits(z, 5, &hdist) || !inf_bits(z, 4, &hclen)) return 0;
      int nlen = (int) hlit + 257, ndist = (int) hdist + 1, ncode = (int) hclen + 4;
      if (nlen > 286 || ndist > 30) return 0;
      BYTE l[320];
      memset(l, 0, sizeof l);
      for (int i = 0; i < ncode; i++) { if (!inf_bits(z, 3, &v)) return 0; l[ORD[i]] = (BYTE) v; }
      huff_build(&lc, l, 19);
      int index = 0;
      while (index < nlen + ndist) {
        int sym = huff_decode(z, &lc);
        if (sym < 0) return 0;
        if (sym < 16) { l[index++] = (BYTE) sym; continue; }
        BYTE len = 0;
        if (sym == 16) {
          if (index == 0 || !inf_bits(z, 2, &v)) return 0;
          len = l[index - 1]; sym = 3 + (int) v;
        } else if (sym == 17) { if (!inf_bits(z, 3, &v)) return 0; sym = 3 + (int) v; }
        else { if (!inf_bits(z, 7, &v)) return 0; sym = 11 + (int) v; }
        if (index + sym > nlen + ndist) return 0;
        while (sym--) l[index++] = len;
      }
      huff_build(&lc, l, nlen);
      huff_build(&dc, l + nlen, ndist);
      if (!inf_codes(z, &lc, &dc)) return 0;
    } else return 0;
  } while (!last);
  return 1;
}
/* one file of a zip archive, inflated; malloc'd, NUL terminated */
static char *zip_read(const wchar_t *path, const char *want, size_t *size)
{
  FILE *f = _wfopen(path, L"rb");
  if (f == NULL) return NULL;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  BYTE *d = n > 22 ? (BYTE *) malloc((size_t) n) : NULL;
  if (d == NULL || fread(d, 1, (size_t) n, f) != (size_t) n) { fclose(f); free(d); return NULL; }
  fclose(f);
  char *res = NULL;
  long e = n - 22;
  while (e >= 0 && e > n - 22 - 0x10000 && *(DWORD *) (d + e) != 0x06054b50) e--;
  if (e >= 0 && *(DWORD *) (d + e) == 0x06054b50) {
    DWORD cd = *(DWORD *) (d + e + 16);
    WORD cnt = *(WORD *) (d + e + 10);
    size_t wl = strlen(want);
    for (WORD i = 0; i < cnt && cd + 46 <= (DWORD) n && *(DWORD *) (d + cd) == 0x02014b50; i++) {
      WORD method = *(WORD *) (d + cd + 10), nl = *(WORD *) (d + cd + 28), xl = *(WORD *) (d + cd + 30), cl = *(WORD *) (d + cd + 32);
      DWORD csz = *(DWORD *) (d + cd + 20), usz = *(DWORD *) (d + cd + 24), lo = *(DWORD *) (d + cd + 42);
      if (nl == wl && cd + 46 + nl <= (DWORD) n && memcmp(d + cd + 46, want, wl) == 0 && lo + 30 <= (DWORD) n &&
          *(DWORD *) (d + lo) == 0x04034b50 && usz < 0x10000000) {
        DWORD data = lo + 30 + *(WORD *) (d + lo + 26) + *(WORD *) (d + lo + 28);
        if (data + csz > (DWORD) n) break;
        res = (char *) malloc((size_t) usz + 1);
        if (res == NULL) break;
        if (method == 0 && csz == usz) memcpy(res, d + data, usz);
        else if (method == 8) {
          Inflate z;
          memset(&z, 0, sizeof z);
          z.in = d + data; z.inlen = csz; z.out = (BYTE *) res; z.outcap = usz;
          if (!inflate_raw(&z) || z.outlen != usz) { free(res); res = NULL; break; }
        } else { free(res); res = NULL; break; }
        res[usz] = 0;
        *size = usz;
        break;
      }
      cd += 46 + nl + xl + cl;
    }
  }
  free(d);
  return res;
}
typedef struct { DWORD parent, child; char point[48]; BYTE own; } PieceLink;   /* own: also in the server's save */
static PieceLink *g_piece;                 /* open addressing on (parent, point) */
static int g_piece_cap, g_piece_n;
static volatile LONG g_piece_fixed, g_piece_same, g_piece_moved, g_piece_missing;
static unsigned piece_hash(DWORD parent, const char *point)
{
  unsigned h = 2166136261u ^ parent;
  for (const char *c = point; *c; c++) h = (h ^ (BYTE) *c) * 16777619u;
  return h;
}
static void piece_table_free(void)
{
  free(g_piece); g_piece = NULL; g_piece_cap = g_piece_n = 0;
}
static DWORD piece_lookup(DWORD parent, const char *point);
static int piece_slot(DWORD parent, const char *point);
static void piece_table_load(const char *host_save, const char *own_save)
{
  piece_table_free();
  g_piece_fixed = g_piece_same = g_piece_moved = g_piece_missing = 0;
  g_piece_reserved = 0;
  wchar_t path[MAX_PATH * 2];
  save_folder_path(host_save, L".sav", path, MAX_PATH * 2);
  size_t size = 0;
  char *scn = path[0] ? zip_read(path, "map.scn", &size) : NULL;
  if (scn == NULL) { logf_("ERROR: pieces: map.scn of '%s' not readable: piece ids not restored", host_save); return; }
  int links = 0;
  for (char *q = strstr(scn, "{Link "); q; q = strstr(q + 6, "{Link ")) links++;
  g_piece_cap = 1;
  while (g_piece_cap < links * 2 + 16) g_piece_cap <<= 1;
  g_piece = (PieceLink *) calloc((size_t) g_piece_cap, sizeof *g_piece);
  if (g_piece == NULL) { free(scn); g_piece_cap = 0; return; }
  for (char *q = strstr(scn, "{Link "); q; q = strstr(q + 6, "{Link ")) {
    unsigned c = 0, par = 0;
    char point[48];
    if (sscanf(q, "{Link %x {%x \"%47[^\"]\"}}", &c, &par, point) != 3) continue;
    unsigned h = piece_hash(par, point) & (unsigned) (g_piece_cap - 1);
    while (g_piece[h].point[0] && !(g_piece[h].parent == par && strcmp(g_piece[h].point, point) == 0))
      h = (h + 1) & (unsigned) (g_piece_cap - 1);
    if (g_piece[h].point[0] == 0) g_piece_n++;
    g_piece[h].parent = par; g_piece[h].child = c;
    strcpy(g_piece[h].point, point);
  }
  free(scn);
  int own = 0;
  save_folder_path(own_save, L".sav", path, MAX_PATH * 2);
  size_t osize = 0;
  char *oscn = path[0] ? zip_read(path, "map.scn", &osize) : NULL;
  for (char *q = oscn ? strstr(oscn, "{Link ") : NULL; q; q = strstr(q + 6, "{Link ")) {
    unsigned c = 0, par = 0;
    char point[48];
    if (sscanf(q, "{Link %x {%x \"%47[^\"]\"}}", &c, &par, point) != 3) continue;
    int k = piece_slot(par, point);
    if (k >= 0 && g_piece[k].child == c) { g_piece[k].own = 1; own++; }
  }
  if (oscn == NULL) logf_("pieces: the server's own save '%s' not readable", own_save);
  free(oscn);
  logf_("pieces: %d building piece links read from '%s' (map.scn %lu bytes), %d also in the server's save", g_piece_n,
        host_save, (unsigned long) size, own);
}
static int piece_slot(DWORD parent, const char *point)
{
  if (g_piece_n == 0) return -1;
  unsigned h = piece_hash(parent, point) & (unsigned) (g_piece_cap - 1);
  for (int k = 0; k < g_piece_cap && g_piece[h].point[0]; k++, h = (h + 1) & (unsigned) (g_piece_cap - 1))
    if (g_piece[h].parent == parent && strcmp(g_piece[h].point, point) == 0) return (int) h;
  return -1;
}
static DWORD piece_lookup(DWORD parent, const char *point)
{
  int k = piece_slot(parent, point);
  return k < 0 ? 0 : g_piece[k].child;
}
/* server, while a checkpoint loads: at the first id handed out from the network pool (the load builds the pool)
 * the host's piece ids are reserved, so no other new entity gets one before its piece is linked (a new entity's id
 * goes to the clients when it is created: it cannot be moved afterwards). */
static int on_uid_alloc_server(void *pool, void *out)
{
  (void) out;
  if (!g_is_server || g_remap_active <= 0 || g_piece_n == 0 || g_piece_reserved || g_uid_mark == NULL || g_uid_registry == NULL)
    return 0;
  BYTE *reg = (BYTE *) g_uid_registry(), *np = NULL;
  DWORD base = 0, cnt = 0;
  if (reg == NULL || !safe_read(reg + 0x20, &np, sizeof np) || np != (BYTE *) pool || !safe_read(reg + 0x18, &base, 4) ||
      !safe_read(reg + 0x10, &cnt, 4))
    return 0;
  g_piece_reserved = 1;
  long marked = 0, busy = 0, outside = 0;
  for (int i = 0; i < g_piece_cap; i++) {
    if (g_piece[i].point[0] == 0 || g_piece[i].own) continue;
    DWORD d = g_piece[i].child;
    if (d < base || d - base >= cnt) { outside++; continue; }
    if (g_uid_mark(pool, (int) (d - base))) marked++; else busy++;
  }
  logf_("pieces: %ld piece ids reserved in the network id pool (%ld already used, %ld outside it)", marked, busy, outside);
  return 0;
}

/* server, while a checkpoint loads: the piece about to be linked to slot `slot` of the placer gets the host's id */
static void restore_piece_id(BYTE *placer, BYTE *child, int slot)
{
  if (!g_is_server || g_remap_active <= 0 || g_piece_n == 0 || g_rekey_orig == NULL) return;
  BYTE *parent = NULL, *sb = NULL, *se = NULL;
  DWORD pid = 0, cid = 0;
  if (!safe_read(placer + 0x40, &parent, sizeof parent) || parent == NULL || !safe_read(parent + 0xc0, &pid, 4) ||
      !safe_read(placer + 0x28, &sb, sizeof sb) || !safe_read(placer + 0x30, &se, sizeof se) || sb == NULL ||
      slot < 0 || (SIZE_T) slot >= (SIZE_T) (se - sb) / 0x298 || !safe_read(child + 0xc0, &cid, 4))
    return;
  char point[64];
  msvc_cstr((const MsvcString *) (sb + (SIZE_T) slot * 0x298 + 0x40), point, sizeof point);
  DWORD want = piece_lookup(pid, point);
  if (want == 0) { InterlockedIncrement(&g_piece_missing); return; }
  if (want == cid) { InterlockedIncrement(&g_piece_same); return; }
  BYTE cf = 0;
  if (!safe_read(child + 0x30, &cf, 1) || !(cf & 1)) return;
  BYTE *holder = entity_map_find(want);
  char a[200], b[200];
  if (holder && holder != child) {
    DWORD fresh = fresh_entity_id(want);
    if (fresh == 0) { logf_("ERROR: pieces: no free id for %s", entity_label(holder, b, sizeof b)); return; }
    rekey_entity(holder, fresh);
    LONG m = InterlockedIncrement(&g_piece_moved);
    if (m <= 5) logf_("pieces: %s moved from id %lu to %lu for %s", entity_label(holder, b, sizeof b), (unsigned long) want,
                      (unsigned long) fresh, entity_label(child, a, sizeof a));
  }
  rekey_entity(child, want);
  LONG n = InterlockedIncrement(&g_piece_fixed);
  if (n <= 5) logf_("pieces: %s of building %lu (%s) id %lu -> %lu", entity_label(child, a, sizeof a), (unsigned long) pid,
                    point, (unsigned long) cid, (unsigned long) want);
}

static int on_piece_link(void *placer, void *child, INT64 slot)
{
  restore_piece_id((BYTE *) placer, (BYTE *) child, (int) (short) slot);
  return 0;
}
static void *g_link_orig;
static const int SIG_LINK[] = { 0x4C,0x8B,0xDC,0x66,0x45,0x89,0x43,0x18,0x49,0x89,0x53,0x10,0x49,0x89,0x4B,0x08,
  0x55,0x53,0x41,0x55,0x41,0x56,0x49,0x8D,0xAB,0xF8,0xFE,0xFF,0xFF };
/* eGameEntityPlacer link (0x78f2d0 client, 0x5a2610 server): placer, entity, slot index */
static void install_piece_link(void)
{
  BYTE *at = NULL;
  int n = scan(SIG_LINK, COUNT(SIG_LINK), &at);
  if (n == 1) install_entry_hook(at, 8, (EntryHandler) (void *) on_piece_link, &g_link_orig, "pieces: link");
  else logf_("ERROR: pieces: link %d matches: piece ids not restored", n);
}

static void install_entity_map_fix(void)
{
  int fixed = 0;
  BYTE *from = g_text;
  SIZE_T left = g_text_size;
  for (int k = 0; k < 4; k++) {
    BYTE *at = NULL;
    int n = scan_in(from, left, SIG_UNREGISTER_ERASE, COUNT(SIG_UNREGISTER_ERASE), &at);
    if (n == 0) break;
    BYTE *call = at + 0x15;
    if (g_entity_map == NULL) g_entity_map = (BYTE **) (at + 0x15 + *(INT32 *) (at + 0x11));
    BYTE *erase = call + 5 + *(INT32 *) (call + 1);
    BYTE *stub = alloc_near_module(0x100);
    if (stub == NULL) { logf_("ERROR: entity map fix: no memory near the module"); break; }
    BYTE *p = stub;
    static const BYTE head[] = { 0x48, 0x3B, 0x11, 0x74, 0x14,             /* cmp rdx,[rcx]; je skip (not in the map) */
                                 0x48, 0x3B, 0x7A, 0x28, 0x75, 0x0E };     /* cmp rdi,[rdx+28h]; jne skip (another's) */
    memcpy(p, head, sizeof head); p += sizeof head;
    p[0] = 0xFF; p[1] = 0x25; *(INT32 *) (p + 2) = 0; *(void **) (p + 6) = erase; p += 14;   /* jmp erase */
    static const BYTE skip[] = { 0x48, 0x83, 0x04, 0x24, 0x0D,             /* add [rsp],0Dh: past delete */
                                 0x8B, 0xCB, 0x48, 0x8B, 0xD7 };           /* mov ecx,ebx; mov rdx,rdi */
    memcpy(p, skip, sizeof skip); p += sizeof skip;
    p[0] = 0xFF; p[1] = 0x25; *(INT32 *) (p + 2) = 0; *(void **) (p + 6) = (void *) on_unregister_missing; p += 14;
    FlushInstructionCache(GetCurrentProcess(), stub, 0x100);
    BYTE c[5] = { 0xE8, 0, 0, 0, 0 };
    *(INT32 *) (c + 1) = rel32(call + 5, stub);
    if (write_code(call, c, 5)) {
      fixed++;
      logf_("entity map fix: unregister erase at +0x%llx", (unsigned long long) (call - g_base));
    }
    left -= (SIZE_T) (at + 1 - from);
    from = at + 1;
  }
  if (fixed == 0) logf_("ERROR: entity map fix: unregister erase site not found");
  if (g_entity_map) install_entity_id_moves();
  if (g_is_server) install_piece_link();
}

/* Automatic restart after "Reload" (host client only).  The reload is armed on every peer by the
 * replicated command; the host then does what it would do by hand: Esc menu > close / abandon (the confirm
 * handler "gui.gm.leave", client 0x2df480) and, back in the lobby, the start button (0x2f80b0:
 * session service vtable +0x158).  GUI code must run on the main thread: the game window is subclassed and the
 * steps are driven by a timer posted to it. */
typedef void *(*GetterFn)(void);
typedef void *(*SessionOfFn)(void *svc);
typedef char (*BoolOfFn)(void *session);
typedef void (*LeaveFn)(void *capture, int button);
static GetterFn g_session_service;      /* 0xc65bc0 */
static SessionOfFn g_session_of;        /* 0xc80750 */
static BoolOfFn g_can_start;            /* 0xc3cec0 */
static BoolOfFn g_is_campaign;          /* 0xc409d0 */
static GetterFn g_game_client;          /* 0xc65c20 */
static LeaveFn g_leave;                 /* 0x2df480 */
static HWND g_auto_hwnd;
static WNDPROC g_auto_prev_proc;
static volatile LONG g_auto_state;      /* 0 idle, 1 leave pending, 2 waiting for the lobby */
static ULONGLONG g_auto_t0;
#define AUTO_MSG (WM_APP + 0x4C)
#define AUTO_TIMER 0xC0C1

static int vcall_bool(void *obj, int off)
{
  if (obj == NULL) return 0;
  void **vt = *(void ***) obj;
  return ((char (*)(void *)) vt[off / 8])(obj) != 0;
}
static int server_marker_present(void)
{
  wchar_t mp[MAX_PATH];
  DWORD n = GetTempPathW(MAX_PATH, mp);
  if (n == 0 || n > MAX_PATH - 48) return 0;
  wcscat(mp, L"coop_checkpoint_reload_server.txt");
  return GetFileAttributesW(mp) != INVALID_FILE_ATTRIBUTES;
}
static int client_marker_present(void)
{
  char m[512], a[512];
  return read_marker(m, a, sizeof m);
}
static int client_is_host(void)
{
  return g_game_client != NULL && vcall_bool(g_game_client(), 0xb8);
}
static volatile LONG g_auto_plain;      /* restart without a checkpoint (menu Restart) */
static int switch_lobby_map(void *svc);
static ULONGLONG g_switch_t;            /* when the lobby map was switched */
static void auto_step(HWND hwnd)
{
  ULONGLONG now = GetTickCount64();
  LONG st = g_auto_state;
  if (st == 1) {
    /* the server sends cs:L to every client together: the host has it, the others get it within network latency */
    if (now - g_auto_t0 < (g_auto_plain ? 0ULL : 500ULL)) return;
    void *gc = g_game_client();
    int host = vcall_bool(gc, 0xb8);
    int srv = g_auto_plain || server_marker_present();
    if (!host || !srv) {
      logf_("auto restart: not the host (host %d, local server armed %d): waiting for the host", host, srv);
      g_auto_state = 0; KillTimer(hwnd, AUTO_TIMER); return;
    }
    void *svc = g_session_service();
    int campaign = svc ? g_is_campaign(g_session_of(svc)) != 0 : 0;
    __attribute__((aligned(16))) void *capture[4] = { NULL, NULL, (void *) (ULONG_PTR) (campaign ? 1 : 0), NULL };
    logf_("auto restart: leaving the match (%s)", campaign ? "campaign: abandon" : "close game");
    g_auto_state = 2;
    g_auto_t0 = now;
    g_leave(capture, 4);
    return;
  }
  if (st == 2) {
    if (now - g_auto_t0 > 90000) {
      logf_("auto restart: the lobby did not become ready in 90 s: start the mission by hand");
      g_auto_state = 0; KillTimer(hwnd, AUTO_TIMER); return;
    }
    if (!g_auto_plain && !client_marker_present()) { /* the mission already started (by hand?) */
      logf_("auto restart: reload no longer armed: done");
      g_auto_state = 0; KillTimer(hwnd, AUTO_TIMER); return;
    }
    if (now - g_auto_t0 < 500) return;
    void *svc = g_session_service();
    if (svc == NULL || !vcall_bool(svc, 0xb8)) return;
    void *session = g_session_of(svc);
    if (session == NULL || !g_can_start(session)) return;
    if (!g_auto_plain && g_switch_map[0]) {
      int r = switch_lobby_map(svc);
      if (r < 0) { g_auto_state = 0; g_switch_map[0] = 0; KillTimer(hwnd, AUTO_TIMER); return; }
      if (r > 0) { g_switch_t = now; return; }          /* switched: let the lobby settle first */
      g_switch_map[0] = 0;
    }
    if (g_switch_t && now - g_switch_t < 3000) return;
    g_switch_t = 0;
    logf_("auto restart: lobby ready after %llu ms: starting the mission", (unsigned long long) (now - g_auto_t0));
    g_auto_state = 0;
    g_auto_plain = 0;
    KillTimer(hwnd, AUTO_TIMER);
    void **vt = *(void ***) svc;
    ((void (*)(void *)) vt[0x158 / 8])(svc);
  }
}
static LRESULT CALLBACK auto_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
  if (msg == AUTO_MSG + 2) {               /* the screenshot of a save in progress (main thread) */
    run_shot_job();
    return 0;
  }
  if (msg == AUTO_MSG + 1) {               /* a save was written: refresh the save list (main thread) */
    scan_saves();
    return 0;
  }
  if (msg == AUTO_MSG) {
    SetTimer(hwnd, AUTO_TIMER, 250, NULL);
    return 0;
  }
  if (msg == WM_TIMER && wp == AUTO_TIMER) {
    auto_step(hwnd);
    return 0;
  }
  return CallWindowProcW(g_auto_prev_proc, hwnd, msg, wp, lp);
}
static BOOL CALLBACK find_main_window(HWND h, LPARAM lp)
{
  if (GetWindowThreadProcessId(h, NULL) == g_main_tid && IsWindowVisible(h) && GetWindow(h, GW_OWNER) == NULL) {
    *(HWND *) lp = h;
    return FALSE;
  }
  return TRUE;
}
static int ensure_window_hook(void)
{
  if (g_auto_hwnd != NULL) return 1;
  HWND h = NULL;
  EnumWindows(find_main_window, (LPARAM) &h);
  if (h == NULL) { logf_("auto restart: game window not found"); return 0; }
  g_auto_prev_proc = (WNDPROC) SetWindowLongPtrW(h, GWLP_WNDPROC, (LONG_PTR) auto_wndproc);
  if (g_auto_prev_proc == NULL) { logf_("auto restart: cannot subclass the game window"); return 0; }
  g_auto_hwnd = h;
  return 1;
}
static int post_shot_job(void)
{
  return ensure_window_hook() && PostMessageW(g_auto_hwnd, AUTO_MSG + 2, 0, 0);
}
static void refresh_save_list(void)
{
  if (ensure_window_hook()) PostMessageW(g_auto_hwnd, AUTO_MSG + 1, 0, 0);
}
static void auto_restart_request(void)
{
  if (g_leave == NULL) return;
  if (!ensure_window_hook()) return;
  g_auto_t0 = GetTickCount64();
  g_auto_state = 1;
  PostMessageW(g_auto_hwnd, AUTO_MSG, 0, 0);
  logf_("auto restart: scheduled%s", g_auto_plain ? " (restart without a checkpoint)" : "");
}

/* ---- host menu: Save / Load / Restart in a coop match ----
 * eGUI_PageGameMenu builds Save (id 7), Load (8) and Restart (9) only when is_network_session is false; the call
 * in front of "button/save" is redirected so the host gets them.  Their handlers open the game's own dialogs:
 *  - Save dialog -> the game control's manual save (client 1.069 0xb11870, rdx = name): the host sends the name
 *    to its local server instead, which saves inside its quant and makes every client save (cs:S<id>).
 *  - Load dialog (eGUI_LoadGameDialog, slot 34, event 10 = Load): the host sends the selected save to the server,
 *    which arms the reload on every peer (cs:L<id>); the host then leaves and restarts the mission.
 *  - Restart (eGUI_PageGameMenu handler, event 9): leave and start the same mission again. */
static BoolFn g_menu_net_orig, g_menu_save_off_orig;
/* a coop match of this host: a network session with our local dedicated server connected and running.
 * A Conquest battle is a network session without a dedicated server: the game's own behaviour is kept there. */
static int coop_server_alive(void)
{
  DWORD pid = g_ipc ? (DWORD) g_ipc->server_pid : 0;
  if (pid == 0) return 0;
  HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
  if (h == NULL) return 0;
  int alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
  CloseHandle(h);
  return alive;
}
/* coop campaign and skirmish missions are "single/..."; Conquest battles ("multi/dcg_...") keep the game's own
 * behaviour (single-player Conquest has no save or load in a battle either: it saves between battles) */
static int coop_mission(void)
{
  return strncmp(g_mission_path, "single/", 7) == 0;
}
static int coop_host(void)
{
  return g_ipc != NULL && client_is_host() && coop_mission() && coop_server_alive();
}
static char menu_is_network(void)
{
  char r = g_menu_net_orig();
  if (r && coop_host()) return 0;
  return r;
}
/* the Save button is then disabled when GameProgress is 2 (lost) or by a second test that is true in a
 * network game: that test (only at this call site) is false for the host */
static char menu_save_disabled(void)
{
  char r = g_menu_save_off_orig();
  if (r && g_patch_is_network && g_patch_is_network() && coop_host()) return 0;
  return r;
}

static int host_request(LONG op, const char *name)
{
  if (g_ipc == NULL) return 0;
  strncpy(g_ipc->name, name, sizeof g_ipc->name - 1);
  g_ipc->name[sizeof g_ipc->name - 1] = 0;
  strncpy(g_ipc->prefix, g_save_prefix, sizeof g_ipc->prefix - 1);
  g_ipc->prefix[sizeof g_ipc->prefix - 1] = 0;
  strncpy(g_ipc->mission, op == IPC_LOAD ? g_switch_map : "", sizeof g_ipc->mission - 1);
  g_ipc->mission[sizeof g_ipc->mission - 1] = 0;
  g_ipc->op = op;
  MemoryBarrier();
  LONG s = InterlockedIncrement(&g_ipc->seq);
  logf_("saves: request %ld to the local server: %s '%s'", (long) s, op == IPC_SAVE ? "save" : "load", name);
  return 1;
}

static int on_manual_save(void *gc, void *name)
{
  (void) gc;
  if (g_patch_is_network == NULL || !g_patch_is_network() || !coop_server_alive() || !coop_mission()) return 0;
  char n[128];
  msvc_cstr((const MsvcString *) name, n, sizeof n);
  if (!client_is_host() || g_ipc == NULL || n[0] == 0) { logf_("saves: menu save '%s' ignored (not the host)", n); return 1; }
  strcpy(g_pending_save, n);
  host_request(IPC_SAVE, n);
  return 1;
}

/* the profile save folder from a save info: the std::string in it that holds ".../save/..." */
static void learn_prefix_from_info(BYTE *info)
{
  for (int off = 8; off < 0x1000; off += 8) {
    MsvcString s;
    if (!safe_read(info + off, &s, sizeof s) || s.size < 8 || s.size > 400 || s.cap < s.size || s.cap > 0x10000) continue;
    char buf[401];
    msvc_cstr((const MsvcString *) (info + off), buf, sizeof buf);
    if (strstr(buf, "profiles/") && strstr(buf, "/save/")) { learn_save_prefix(buf); return; }
  }
}

static int host_menu_active(void)
{
  return g_patch_is_network && g_patch_is_network() && coop_host();
}

/* the mission of a save info (eSceneSaveInfo): +0x78 -> its game settings, +0x90 the mission path std::string
 * ("single/05-eng/1944_06_05_pegasus"; +0xe0 holds "/map/<mission>/"), read from the save's status {manager {origin}} */
static int mission_from_info(BYTE *info, char *out, size_t cap)
{
  BYTE *g = NULL;
  MsvcString m;
  if (!safe_read(info + 0x78, &g, sizeof g) || g == NULL || !safe_read(g + 0x90, &m, sizeof m)) return 0;
  if (m.size < 3 || m.size >= cap || m.size > 290 || m.cap < m.size || m.cap > 0x10000) return 0;
  char buf[300];
  msvc_cstr((const MsvcString *) (g + 0x90), buf, sizeof buf);
  if (strlen(buf) != m.size || strchr(buf, '/') == NULL || strpbrk(buf, " :\\") != NULL) return 0;
  strcpy(out, buf);
  return 1;
}

/* the host chose a save (eSceneSaveInfo; vfunc 4 = its name) in the load dialog */
static void host_load_info(BYTE *info)
{
  if (info == NULL) { logf_("saves: load: no save selected"); return; }
  typedef MsvcString *(*NameFn)(void *info, MsvcString *out);
  MsvcString *out = (MsvcString *) calloc(1, 0x40);   /* filled by the game; leaked on purpose */
  char n[128];
  msvc_cstr(((NameFn) (*(void ***) info)[4])(info, out), n, sizeof n);
  learn_prefix_from_info(info);
  if (n[0] == 0) { logf_("saves: load: save name unknown"); return; }
  /* the mission of the save: its origin ("<mission>:<n>", the lobby map), else its metadata */
  /* the lobby map of the save: from its metadata (written by this host), else its mission + ":0" */
  g_switch_map[0] = 0;
  char mission[512], map[300];
  int b, c;
  if (!read_meta_map(n, map, sizeof map) || !read_meta(n, mission, sizeof mission, &b, &c) ||
      strncmp(map, mission, strlen(mission)) != 0 || map[strlen(mission)] != ':') {
    map[0] = 0;
    if (!mission_from_info(info, mission, sizeof mission) && !read_meta(n, mission, sizeof mission, &b, &c)) mission[0] = 0;
    if (mission[0] && strlen(mission) + 3 < sizeof map) snprintf(map, sizeof map, "%s:0", mission);
  }
  strcpy(g_switch_map, map);
  logf_("saves: '%s' is a save of '%s'", n, g_switch_map[0] ? g_switch_map : "?");

  strcpy(g_pending_load, n);
  host_request(IPC_LOAD, n);
}

/* Save::ScanSaves fills the save manager's vector (+8 begin, +0x10 end) and sorts it: the sort call is
 * redirected to keep only the host's coop saves in a network game and to hide them in single player
 * (the server's and the other players' copies, "coopsrv_<id>" / "coopcli_<id>", are always hidden) */
typedef void (*SortFn)(void **begin, void **end, LONG_PTR count, ULONG_PTR pred);
static SortFn g_scan_sort_orig, g_scan_sort2_orig;
static BYTE **g_scan2_owner;           /* slot written by the second site's stub: r14 = the list owner */
static void filter_save_list(void **vec, void ***pend, LONG_PTR *pcount, void **begin);
static void on_scan_sort(void **begin, void **end, LONG_PTR count, ULONG_PTR pred)
{
  void **vec = g_save_manager ? (void **) (g_save_manager + 8) : NULL;
  filter_save_list(vec, &end, &count, begin);
  g_scan_sort_orig(begin, end, count, pred);
}
static void on_scan_sort2(void **begin, void **end, LONG_PTR count, ULONG_PTR pred)
{
  BYTE *owner = g_scan2_owner ? *g_scan2_owner : NULL;
  filter_save_list(owner ? (void **) (owner + 8) : NULL, &end, &count, begin);
  g_scan_sort2_orig(begin, end, count, pred);
}
static void filter_save_list(void **vec, void ***pend, LONG_PTR *pcount, void **begin)
{
  void **end = *pend;
  LONG_PTR count = *pcount;
  if (vec && vec[0] == (void *) begin && vec[1] == (void *) end && begin < end) {
    int net = g_patch_is_network && g_patch_is_network() && coop_server_alive() && coop_mission();
    if (net) registry_prune();
    learn_prefix_from_info((BYTE *) *begin);
    void **w = begin;
    int dropped = 0;
    for (void **r = begin; r < end; r++) {
      typedef MsvcString *(*NameFn)(void *info, MsvcString *out);
      MsvcString *out = (MsvcString *) calloc(1, 0x40);
      char n[160];
      n[0] = 0;
      if (out) msvc_cstr(((NameFn) (*(void ***) *r)[4])(*r, out), n, sizeof n);
      free(out);
      int coop = n[0] && registry_has(n);
      int copy = strncmp(n, "coopsrv_", 8) == 0 || strncmp(n, "coopcli_", 8) == 0;   /* server / other players' copies */
      if (!copy && coop == net) *w++ = *r;
      else dropped++;
    }
    if (dropped) {
      vec[1] = (void *) w;
      end = w;
      count = w - begin;
    }
  }
  *pend = end;
  *pcount = count;
}
/* mov rdx,[r14+10h]; mov rcx,[r14+8]; mov r8,rdx; movzx r9d,byte [rbp+..]; sub r8,rcx; sar r8,3; call <sort>;
 * the campaign / Conquest scan has the same sort call followed by lea rcx,[rbp-8] */
static const int SIG_SCAN_SORT2[] = {
  0x49,0x8B,0x56,0x10,0x49,0x8B,0x4E,0x08,0x4C,0x8B,0xC2,0x44,0x0F,0xB6,0x8D,W,W,W,W,0x4C,0x2B,0xC1,0x49,0xC1,0xF8,
  0x03,0xE8,W,W,W,W,0x48,0x8D,0x4D,0xF8 };
static const int SIG_SCAN_SORT[] = {
  0x49,0x8B,0x56,0x10,0x49,0x8B,0x4E,0x08,0x4C,0x8B,0xC2,0x44,0x0F,0xB6,0x8D,W,W,W,W,0x4C,0x2B,0xC1,0x49,0xC1,0xF8,
  0x03,0xE8,W,W,W,W,0x48,0x8D,0x4D,0x90 };   /* (the campaign scan has the same sort call, then lea rcx,[rbp-8]) */

typedef void (*EventFn)(void *self, void *event);
typedef void *(*ListItemFn)(void *listbox, int index);
static EventFn g_load_dlg_orig;
static ListItemFn g_list_item;
static void on_load_dialog_event(BYTE *self, BYTE *event)
{
  DWORD id = 0;
  safe_read(event + 8, &id, sizeof id);
  if (id == 10 && host_menu_active() && g_list_item) {
    BYTE *list = NULL, *item = NULL, *info = NULL;
    safe_read(self + 0x1c8, &list, sizeof list);
    if (list) item = (BYTE *) g_list_item(list, -1);
    if (item) safe_read(item + 0x150, &info, sizeof info);
    host_load_info(info);
    return;
  }
  g_load_dlg_orig(self, event);
}

/* Load after the "current progress will be lost" confirmation: the dialog's load(dialog, save info), which ends
 * the network session and starts a single-player load */
static void *g_dialog_load_orig;
static int on_dialog_load(void *dialog, void *info)
{
  (void) dialog;
  if (!host_menu_active()) return 0;
  host_load_info((BYTE *) info);
  return 1;
}
static const int SIG_DIALOG_LOAD[] = {
  0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x74,0x24,0x10,0x57,0x48,0x83,0xEC,0x40,0x48,0x8B,0xDA,0x48,0x8B,0xF1,
  0xE8,W,W,W,W,0x48,0x8B,0xC8,0x48,0x8D,0x15,W,W,W,W,0xE8,W,W,W,W,0x48,0x85,0xDB,0x0F,0x84 };

/* Restart: the game asks for confirmation; its "gui.gm.restart" lambda (button 4 = yes) restarts a single-player
 * scene.  For the host of a coop match the yes leaves the match and starts the same mission again instead. */
static void *g_restart_yes_orig;
static int on_restart_confirm(void *lambda, void *button)
{
  (void) lambda;
  int b = 0;
  safe_read(button, &b, sizeof b);
  if (b != 4 || g_patch_is_network == NULL || !g_patch_is_network() || !coop_host()) return 0;
  logf_("saves: host restarts the mission");
  g_auto_plain = 1;
  auto_restart_request();
  return 1;
}
static const int SIG_RESTART_CONFIRM[] = {
  0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x60,0x8B,0x3A,0x48,0x8B,0xD9,0xE8,W,W,W,W,0x48,0x8B,0xC8,0x48,0x8D,0x15,
  W,W,W,W,0xE8,W,W,W,W,0x48,0x8B,0x4B,0x08,0x48,0x85,0xC9,0x74,W,0x83,0xFF,0x04,0x75,W,0x48,0x8B,0x49,0x60,0xBA,0x0D,
  0x00,0x00,0x00 };

/* the vtable of an RTTI class at a given sub-object offset (find_vtable only finds offset 0) */
static GOH_UNUSED void **find_vtable_at(const char *rtti, DWORD offset)
{
  size_t len = strlen(rtti);
  BYTE *td_name = NULL;
  for (SIZE_T i = 0; i + len < g_image_size; i++)
    if (g_base[i] == '.' && memcmp(g_base + i, rtti, len + 1) == 0) { td_name = g_base + i; break; }
  if (td_name == NULL) return NULL;
  DWORD td_rva = (DWORD) (td_name - 16 - g_base);
  for (SIZE_T i = 0; i + 24 < g_image_size; i += 4) {
    DWORD *col = (DWORD *) (g_base + i);
    if (col[3] != td_rva || col[0] != 1 || col[1] != offset) continue;
    ULONGLONG col_va = (ULONGLONG) (ULONG_PTR) col;
    for (SIZE_T j = 0; j + 16 < g_image_size; j += 8)
      if (*(ULONGLONG *) (g_base + j) == col_va) return (void **) (g_base + j + 8);
  }
  return NULL;
}

/* ---- lobby session settings (to start the mission of a save) ----
 * The lobby's MAPS dialog applies its choices with apply(session, config) (client 1.069 0xc5a1b0, 1.067 0xc39e90):
 * config +0/+1 flags, +8 password, +0x28 int, +0x30 mode, +0x50 map, +0x70/+0x74 ints, +0x78 info, +0x98 flag.
 * The last config is kept (strings copied) so the host can apply the same settings with another map. */
typedef struct {
  BYTE head[8];
  char password[64], mode[128], map[256], info[256];
  INT32 i28, i70, i74;
  BYTE b98;
  void *session;
  int valid;
} SessionConfig;
static SessionConfig g_session_cfg;
/* host: the lobby map of the running mission ("<mission>:<n>"), when the lobby settings are known */
static const char *lobby_map_of(const char *mission)
{
  size_t n = strlen(mission);
  if (!g_session_cfg.valid || n == 0 || _strnicmp(g_session_cfg.map, mission, n) != 0 || g_session_cfg.map[n] != ':') return NULL;
  return g_session_cfg.map;
}
typedef char (*ApplyFn)(void *session, void *config);
static ApplyFn g_apply_orig;
static void *g_apply_orig_raw;
static int on_session_apply(void *session, void *config)
{
  BYTE *c = (BYTE *) config;
  SessionConfig s;
  memset(&s, 0, sizeof s);
  safe_read(c, s.head, 8);
  msvc_cstr((MsvcString *) (c + 0x08), s.password, sizeof s.password);
  msvc_cstr((MsvcString *) (c + 0x30), s.mode, sizeof s.mode);
  msvc_cstr((MsvcString *) (c + 0x50), s.map, sizeof s.map);
  msvc_cstr((MsvcString *) (c + 0x78), s.info, sizeof s.info);
  safe_read(c + 0x28, &s.i28, 4);
  safe_read(c + 0x70, &s.i70, 4);
  safe_read(c + 0x74, &s.i74, 4);
  safe_read(c + 0x98, &s.b98, 1);
  s.session = session;
  s.valid = 1;
  g_session_cfg = s;
  logf_("lobby: session settings applied: mode '%s', map '%s', players %d, info '%.120s', %d/%d/%d/%d/%d/%d (password %s)",
        s.mode, s.map, s.i28, s.info, s.head[0], s.head[1], s.i70, s.i74, s.b98, (int) (session != NULL), s.password[0] ? "set" : "none");
  return 0;
}
static void set_msvc(BYTE *at, const char *text, char **heap)
{
  MsvcString *m = (MsvcString *) at;
  size_t len = strlen(text);
  memset(m, 0, sizeof *m);
  if (len <= 15) { memcpy(m->u.buf, text, len + 1); m->cap = 15; }
  else {
    *heap = (char *) malloc(len + 1);
    if (*heap == NULL) return;
    memcpy(*heap, text, len + 1);
    m->u.ptr = *heap;
    m->cap = len;
  }
  m->size = len;
}
/* The lobby's MAPS dialog changes the settings of a running session like this: a new session object (alloc 0x7c8 +
 * constructor, client 1.069 0xc599c0), apply(new, config), then its callback sends it to the server with
 * update(service, new) (0xc9b130: message 0x51); the server changes the session of every peer. */
typedef void *(*AllocFn)(size_t size);
typedef void *(*CtorFn)(void *mem);
typedef void (*UpdateFn)(void *service, void *session);
static AllocFn g_session_alloc;
static CtorFn g_session_ctor;
static UpdateFn g_session_update;
/* session creation: mov ecx,7C8h; mov [rbp+18h],r14b; call alloc; test rax,rax; je; mov rcx,rax; call ctor;
 * mov rdi,rax; jmp; mov rdi,r14; lea rdx,[rbp-80h]; mov rcx,rdi; call apply */
static const int SIG_NEW_SESSION[] = {
  0xB9,0xC8,0x07,0x00,0x00,0x44,0x88,0x75,0x18,0xE8,W,W,W,W,0x48,0x85,0xC0,0x74,0x0D,0x48,0x8B,0xC8,0xE8,W,W,W,W,
  0x48,0x8B,0xF8,0xEB,0x03,0x49,0x8B,0xFE,0x48,0x8D,0x55,0x80,0x48,0x8B,0xCF,0xE8 };
/* MAPS dialog callback: mov rdx,[rdx]; mov rbx,rcx; mov rcx,[rcx+8]; mov rcx,[rcx+100h]; call update */
static const int SIG_SESSION_UPDATE[] = { 0x48,0x8B,0x12,0x48,0x8B,0xD9,0x48,0x8B,0x49,0x08,0x48,0x8B,0x89,0x00,0x01,0x00,0x00,0xE8 };

/* host, lobby ready: if the save to load is of another mission, send the lobby settings with its map.
 * Returns 1 switched, 0 nothing to do, -1 impossible (the automatic start is cancelled). */
static int switch_lobby_map(void *svc)
{
  if (!g_session_cfg.valid || g_apply_orig == NULL || g_session_alloc == NULL || g_session_update == NULL) {
    logf_("ERROR: saves: lobby settings unknown: cannot switch the map to '%s': choose it and start by hand", g_switch_map);
    return -1;
  }
  if (_stricmp(g_session_cfg.map, g_switch_map) == 0) return 0;
  void *session = g_session_alloc(0x7c8);
  if (session == NULL) return -1;
  session = g_session_ctor(session);           /* kept: the game may hold it (as the dialog's own, 2 KB) */
  __attribute__((aligned(16))) BYTE cfg[0xA0];
  memset(cfg, 0, sizeof cfg);
  char *h[4] = { NULL, NULL, NULL, NULL };
  memcpy(cfg, g_session_cfg.head, 8);
  set_msvc(cfg + 0x08, g_session_cfg.password, &h[0]);
  set_msvc(cfg + 0x30, g_session_cfg.mode, &h[1]);
  set_msvc(cfg + 0x50, g_switch_map, &h[2]);
  set_msvc(cfg + 0x78, g_session_cfg.info, &h[3]);
  *(INT32 *) (cfg + 0x28) = g_session_cfg.i28;
  *(INT32 *) (cfg + 0x70) = g_session_cfg.i70;
  *(INT32 *) (cfg + 0x74) = g_session_cfg.i74;
  cfg[0x98] = g_session_cfg.b98;
  logf_("saves: lobby map '%s' -> '%s' (the save's mission)", g_session_cfg.map, g_switch_map);
  char ok = on_session_apply(session, cfg) == 0 ? g_apply_orig(session, cfg) : 0;   /* the hook records it */
  for (int i = 0; i < 4; i++) free(h[i]);
  if (!ok) { logf_("ERROR: saves: the lobby refused map '%s'", g_switch_map); return -1; }
  g_session_update(svc, session);
  logf_("saves: new lobby settings sent to the server");
  return 1;
}
static const int SIG_SESSION_APPLY[] = {
  0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x6C,0x24,0x10,0x48,0x89,0x74,0x24,0x18,0x57,0x48,0x83,0xEC,0x50,0x48,0x8B,0xFA,
  0x48,0x8B,0xD9,0xE8,W,W,W,W,0x48,0x8D,0x57,0x08,0x48,0x8D,0x4C,0x24,0x30,0x48,0x8B,0x70,0x28,0xE8 };

/* game menu builder: call is_network_session; test al,al; jne <skip>; test dil,dil; jne; lea rcx,["button/save"] */
static const int SIG_MENU_NETCHECK[] = {
  0xE8,W,W,W,W,0x84,0xC0,0x0F,0x85,W,W,W,W,0x40,0x84,0xFF,0x0F,0x85,W,W,W,W,0x48,0x8D,0x0D,W,W,W,W,0xE8 };
/* game control manual save: push rbx; sub rsp,50h; mov rbx,rdx; call; test rax,rax; je; call; mov rcx,[rax+..];
 * call is_campaign; test al,al; je; call; mov rcx,rax; lea rdx,["gc:svcmpgn"] */
static const int SIG_MANUAL_SAVE[] = {
  0x40,0x53,0x48,0x83,0xEC,0x50,0x48,0x8B,0xDA,0xE8,W,W,W,W,0x48,0x85,0xC0,0x74,W,0xE8,W,W,W,W,0x48,0x8B,0x88,W,W,
  0x00,0x00,0xE8,W,W,W,W,0x84,0xC0,0x74,W,0xE8,W,W,W,W,0x48,0x8B,0xC8,0x48,0x8D,0x15 };
/* Save button state: cmp [GameProgress],2; je; call <test>; mov edx,1; test al,al; je */
static const int SIG_MENU_SAVE_STATE[] = {
  0x83,0x3D,W,W,W,W,0x02,0x74,0x0E,0xE8,W,W,W,W,0xBA,0x01,0x00,0x00,0x00,0x84,0xC0,0x74,0x03 };
/* load dialog, event 10: mov rcx,[rdi+1C8h]; mov edx,-1; call <list item> */
static const int SIG_LOAD_LIST_ITEM[] = { 0x48,0x8B,0x8F,0xC8,0x01,0x00,0x00,0xBA,0xFF,0xFF,0xFF,0xFF,0xE8 };
static void *g_manual_save_orig;

static void install_host_menu(void)
{
  ipc_create();
  BYTE *nc = NULL, *ms = NULL, *li = NULL;
  int a = scan(SIG_MENU_NETCHECK, COUNT(SIG_MENU_NETCHECK), &nc);
  int b = scan(SIG_MANUAL_SAVE, COUNT(SIG_MANUAL_SAVE), &ms);
  int c = scan(SIG_LOAD_LIST_ITEM, COUNT(SIG_LOAD_LIST_ITEM), &li);
  void **vl = find_vtable(".?AVeGUI_LoadGameDialog@GUI2@@");
  if (a != 1 || b != 1 || c < 1 || vl == NULL) {
    logf_("ERROR: saves: host menu signatures %d/%d/%d, load dialog %p: menu saves disabled", a, b, c, (void *) vl);
    return;
  }
  g_list_item = (ListItemFn) call_target(li + 12);
  if (!redirect_call(nc, (void *) menu_is_network, (void **) &g_menu_net_orig)) { logf_("ERROR: saves: menu check not redirected"); return; }
  {
    BYTE *ss = NULL;
    int k = scan(SIG_MENU_SAVE_STATE, COUNT(SIG_MENU_SAVE_STATE), &ss);
    if (k == 1 && redirect_call(ss + 9, (void *) menu_save_disabled, (void **) &g_menu_save_off_orig))
      logf_("saves: Save button state at +0x%llx", (unsigned long long) (ss + 9 - g_base));
    else
      logf_("ERROR: saves: Save button state signature matches %d: the button stays disabled", k);
  }
  install_entry_hook(ms, 6, on_manual_save, &g_manual_save_orig, "saves: menu save");
  {
    BYTE *rc = NULL;
    int k = scan(SIG_RESTART_CONFIRM, COUNT(SIG_RESTART_CONFIRM), &rc);
    if (k == 1) install_entry_hook(rc, 5, on_restart_confirm, &g_restart_yes_orig, "saves: menu restart (confirmed)");
    else logf_("ERROR: saves: restart confirmation signature matches %d", k);
  }
  replace_slot(vl, 34, (void *) on_load_dialog_event, (void **) &g_load_dlg_orig);
  {
    BYTE *ap = NULL;
    int k = scan(SIG_SESSION_APPLY, COUNT(SIG_SESSION_APPLY), &ap);
    BYTE *ns = NULL, *up = NULL;
    int k2 = scan(SIG_NEW_SESSION, COUNT(SIG_NEW_SESSION), &ns);
    int k3 = scan(SIG_SESSION_UPDATE, COUNT(SIG_SESSION_UPDATE), &up);
    if (k == 1 && k2 == 1 && k3 == 1 && call_target(ns + 0x2A) == ap) {
      g_session_alloc = (AllocFn) call_target(ns + 9);
      g_session_ctor = (CtorFn) call_target(ns + 0x16);
      g_session_update = (UpdateFn) call_target(up + 0x11);
    } else
      logf_("ERROR: lobby: session signatures %d/%d/%d: loading a save of another mission needs the map chosen by hand", k, k2, k3);
    if (k == 1 && install_entry_hook(ap, 5, on_session_apply, &g_apply_orig_raw, "lobby: session settings"))
      g_apply_orig = (ApplyFn) g_apply_orig_raw;
    else if (k != 1) logf_("ERROR: lobby: session settings signature matches %d", k);
  }
  {
    BYTE *so = NULL;
    int k = scan(SIG_SCAN_SORT, COUNT(SIG_SCAN_SORT), &so);
    if (k == 1 && redirect_call(so + 26, (void *) on_scan_sort, (void **) &g_scan_sort_orig))
      logf_("saves: save list filter at +0x%llx", (unsigned long long) (so + 26 - g_base));
    else
      logf_("ERROR: saves: save list sort signature matches %d: lists not filtered", k);
    BYTE *s2 = NULL;
    k = scan(SIG_SCAN_SORT2, COUNT(SIG_SCAN_SORT2), &s2);
    BYTE *stub = k == 1 ? alloc_near_module(0x40) : NULL;
    if (stub) {
      /* slot (8 bytes); mov [rip-15],r14 (the slot); jmp on_scan_sort2 */
      BYTE *call = s2 + 26, *code = stub + 8;
      memset(stub, 0, 8);
      code[0] = 0x4C; code[1] = 0x89; code[2] = 0x35; *(INT32 *) (code + 3) = (INT32) (stub - (code + 7));
      code[7] = 0xFF; code[8] = 0x25; *(INT32 *) (code + 9) = 0; *(void **) (code + 13) = (void *) on_scan_sort2;
      FlushInstructionCache(GetCurrentProcess(), stub, 0x40);
      g_scan2_owner = (BYTE **) stub;
      g_scan_sort2_orig = (SortFn) call_target(call);
      BYTE c[5] = { 0xE8, 0, 0, 0, 0 };
      *(INT32 *) (c + 1) = rel32(call + 5, code);
      if (write_code(call, c, 5)) logf_("saves: campaign save list filter at +0x%llx", (unsigned long long) (call - g_base));
    } else
      logf_("ERROR: saves: campaign save list sort signature matches %d", k);
  }
  {
    BYTE *dl = NULL;
    int k = scan(SIG_DIALOG_LOAD, COUNT(SIG_DIALOG_LOAD), &dl);
    if (k == 1) install_entry_hook(dl, 5, on_dialog_load, &g_dialog_load_orig, "saves: menu load (confirmed)");
    else logf_("ERROR: saves: dialog load signature matches %d", k);
  }
  logf_("saves: host menu ready: menu check +0x%llx, load dialog handler +0x%llx",
        (unsigned long long) (nc - g_base), (unsigned long long) ((BYTE *) g_load_dlg_orig - g_base));
}
/* start button: push rbx; sub rsp,20h; mov rbx,rcx; mov rcx,[rcx+100h]; call session_of; mov rcx,rax;
 * call can_start; test al,al; je; mov dl,1; mov rcx,rbx; call; mov rcx,[rbx+198h] ... call service */
static const int SIG_LOBBY_START[] = {
  0x40,0x53,0x48,0x83,0xEC,0x20,0x48,0x8B,0xD9,0x48,0x8B,0x89,0x00,0x01,0x00,0x00,0xE8,W,W,W,W,0x48,0x8B,0xC8,
  0xE8,W,W,W,W,0x84,0xC0,0x74,0x3E,0xB2,0x01,0x48,0x8B,0xCB,0xE8,W,W,W,W,0x48,0x8B,0x8B,0x98,0x01,0x00,0x00 };
#define LOBBY_START_SERVICE_CALL 0x45
/* "gui.gm.leave": ... cmp ebx,4; jne; cmp byte [rsi+10h],0; je; mov [rsp+0C0h],rdi; call game_client */
static const int SIG_LEAVE[] = {
  0x48,0x89,0x5C,0x24,0x10,0x56,0x48,0x81,0xEC,0xB0,0x00,0x00,0x00,0x8B,0xDA,0x48,0x8B,0xF1,0xE8,W,W,W,W,
  0x48,0x8B,0xC8,0x48,0x8D,0x15,W,W,W,W,0xE8,W,W,W,W,0x83,0xFB,0x04,0x0F,0x85,W,W,W,W,0x80,0x7E,0x10,0x00,
  0x0F,0x84,W,W,W,W,0x48,0x89,0xBC,0x24,0xC0,0x00,0x00,0x00,0xE8 };
#define LEAVE_GAME_CLIENT_CALL 0x41
/* game menu "close game": call service; mov rcx,rax; call session_of; mov rcx,rax; call is_campaign;
 * test al,al; je; call; lea rdx */
static const int SIG_IS_CAMPAIGN[] = {
  0xE8,W,W,W,W,0x48,0x8B,0xC8,0xE8,W,W,W,W,0x48,0x8B,0xC8,0xE8,W,W,W,W,0x84,0xC0,0x0F,0x84,W,W,W,W,0xE8,W,W,W,W,
  0x48,0x8D,0x15 };
static void install_auto_restart(void)
{
  BYTE *st = NULL, *lv = NULL, *ic = NULL;
  int a = scan(SIG_LOBBY_START, COUNT(SIG_LOBBY_START), &st);
  int b = scan(SIG_LEAVE, COUNT(SIG_LEAVE), &lv);
  int c = scan(SIG_IS_CAMPAIGN, COUNT(SIG_IS_CAMPAIGN), &ic);
  if (a != 1 || b != 1 || c != 1) { logf_("ERROR: auto restart: signatures %d/%d/%d (expected 1/1/1): disabled", a, b, c); return; }
  g_session_of = (SessionOfFn) call_target(st + 0x10);
  g_can_start = (BoolOfFn) call_target(st + 0x18);
  g_session_service = (GetterFn) call_target(st + LOBBY_START_SERVICE_CALL);
  g_game_client = (GetterFn) call_target(lv + LEAVE_GAME_CLIENT_CALL);
  g_is_campaign = (BoolOfFn) call_target(ic + 0x10);
  if ((BYTE *) g_session_service != call_target(ic) || (BYTE *) g_session_of != call_target(ic + 8)) {
    logf_("ERROR: auto restart: inconsistent session functions: disabled"); return;
  }
  g_leave = (LeaveFn) lv;
  logf_("auto restart ready: leave +0x%llx, lobby start via service +0x%llx vtable+0x158",
        (unsigned long long) (lv - g_base), (unsigned long long) ((BYTE *) g_session_service - g_base));
}

static void install_reload(const char *role, int is_server)
{
  g_role = role;
  g_is_server = is_server;
  BYTE *at = NULL;
  int n = scan(SIG_LOAD_FROM_SAVE, COUNT(SIG_LOAD_FROM_SAVE), &at);
  if (n != 1) { logf_("ERROR: reload: load-from-save signature matches %d", n); return; }
  g_path_builder = (PathBuilderFn) (at + 17 + *(INT32 *) (at + 13));
  BYTE *loader = at + 30 + *(INT32 *) (at + 26);
  static const BYTE loader_head[5] = { 0x48, 0x89, 0x5C, 0x24, 0x20 };   /* mov [rsp+20h],rbx */
  if (memcmp(loader, loader_head, 5) != 0) { logf_("ERROR: reload: unexpected scene loader prologue"); return; }
  logf_("reload: path builder +0x%llx", (unsigned long long) ((BYTE *) g_path_builder - g_base));
  if (!install_entry_hook(loader, 5, (EntryHandler) on_scene_load, (void **) &g_loader_orig, "reload: scene loader")) return;
  {
    BYTE *vr = NULL;
    int nv = scan(SIG_VARS_READER, COUNT(SIG_VARS_READER), &vr);
    if (nv == 1) {
      g_vars_load_flag = vr + 7 + *(INT32 *) (vr + 3);
      logf_("reload: script variables are read with the load flag at +0x%llx",
            (unsigned long long) ((BYTE *) g_vars_load_flag - g_base));
    } else
      logf_("ERROR: reload: script variables reader signature matches %d: variables not restored by reloads", nv);
  }
  BYTE *ach = NULL;
  n = scan(SIG_ACHIEVEMENT_EXEC, COUNT(SIG_ACHIEVEMENT_EXEC), &ach);
  if (n != 1) { logf_("ERROR: reload: achievement command signature matches %d", n); return; }
  install_entry_hook(ach, 7, (EntryHandler) on_achievement, &g_achievement_orig, "reload: achievement command");
  {
    BYTE *gt = find_sdl_context_getter(), *ts = NULL;
    if (gt != NULL && scan(SIG_TRIGGER_SER, COUNT(SIG_TRIGGER_SER), &ts) == 1) {
      g_sdl_context = (CtxGetterFn) gt;
      install_entry_hook(ts, 5, (EntryHandler) on_trigger_serialize, (void **) &g_trigger_ser_orig,
                         "reload: trigger serializer (full scripts in checkpoints)");
    } else
      logf_("ERROR: reload: trigger serializer / SDL context not found");
  }
  install_player_ids();
  if (is_server) {
    BYTE *st = NULL;
    n = scan(SIG_SCHEDULER_START, COUNT(SIG_SCHEDULER_START), &st);
    if (n == 0) n = scan(SIG_SCHEDULER_START_1069, COUNT(SIG_SCHEDULER_START_1069), &st);
    if (n != 1) { logf_("ERROR: reload: scheduler start signature matches %d", n); return; }
    install_entry_hook(st, 5, (EntryHandler) on_scheduler_start, (void **) &g_scheduler_start_orig,
                       "reload: master quant scheduler start");
  }
}

/* Heap corruption (c0000374) and other fail-fast errors terminate the process bypassing the game's crash
 * reporter.  ntdll first raises the status as an exception, which a vectored handler sees: log the stack. */
static void describe_address(void *a, char *buf, size_t cap)
{
  HMODULE m = NULL;
  wchar_t path[MAX_PATH];
  if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         (LPCWSTR) a, &m) && m != NULL && GetModuleFileNameW(m, path, MAX_PATH)) {
    wchar_t *b = wcsrchr(path, L'\\');
    snprintf(buf, cap, "%ls+0x%llx", b ? b + 1 : path, (unsigned long long) ((BYTE *) a - (BYTE *) m));
  } else
    snprintf(buf, cap, "%p", a);
}
static volatile LONG g_fatal_logged = 0;
static LONG WINAPI fatal_exception_logger(EXCEPTION_POINTERS *ep)
{
  DWORD code = ep->ExceptionRecord->ExceptionCode;
  if (code != 0xC0000374 && code != 0xC0000409) return EXCEPTION_CONTINUE_SEARCH;
  if (InterlockedIncrement(&g_fatal_logged) > 3) return EXCEPTION_CONTINUE_SEARCH;
  void *frames[62];
  USHORT n = RtlCaptureStackBackTrace(0, 62, frames, NULL);
  char where[128];
  describe_address((void *) ep->ContextRecord->Rip, where, sizeof where);
  logf_("FATAL? exception 0x%08lx at %s (rip), thread %lu, %u frames:", (unsigned long) code, where,
        (unsigned long) GetCurrentThreadId(), (unsigned) n);
  for (USHORT i = 0; i < n; i++) {
    describe_address(frames[i], where, sizeof where);
    logf_("   #%02u %s", (unsigned) i, where);
  }
  return EXCEPTION_CONTINUE_SEARCH;
}
static void install_failfast_logger(void)
{
  if (AddVectoredExceptionHandler(1, fatal_exception_logger)) logf_("diag: fatal exception logger installed");
}

/* Watchdog (diag thread): a checkpoint save / load that lasts more than 4 s is probably stuck: log the stacks
 * of the busy thread and of the main thread once.  The thread is suspended only while its frames are copied
 * (no logging, no allocation while it is suspended). */
static int capture_stack(DWORD tid, void **frames, int cap)
{
  HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
  if (h == NULL) return 0;
  int n = 0;
  __attribute__((aligned(16))) CONTEXT ctx;
  memset(&ctx, 0, sizeof ctx);
  ctx.ContextFlags = CONTEXT_FULL;
  if (SuspendThread(h) != (DWORD) -1) {
    if (GetThreadContext(h, &ctx)) {
      while (n < cap && ctx.Rip != 0) {
        frames[n++] = (void *) ctx.Rip;
        DWORD64 image = 0;
        PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(ctx.Rip, &image, NULL);
        if (rf == NULL) {                                   /* leaf or code without unwind data */
          DWORD64 ret = 0;
          if (!safe_read((void *) ctx.Rsp, &ret, sizeof ret)) break;
          ctx.Rip = ret;
          ctx.Rsp += 8;
        } else {
          void *handler_data = NULL;
          DWORD64 frame = 0;
          RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, ctx.Rip, rf, &ctx, &handler_data, &frame, NULL);
        }
      }
    }
    ResumeThread(h);
  }
  CloseHandle(h);
  return n;
}
static void log_stack(const char *who, DWORD tid)
{
  void *frames[40];
  int n = capture_stack(tid, frames, 40);
  char where[128];
  logf_("WATCHDOG: %s thread %lu, %d frames:", who, (unsigned long) tid, n);
  for (int i = 0; i < n; i++) {
    describe_address(frames[i], where, sizeof where);
    logf_("   #%02d %s", i, where);
  }
}
static ULONGLONG g_watchdog_done;
static void watchdog_check(void)
{
  ULONGLONG since = g_busy_since;
  if (since == 0 || since == g_watchdog_done || GetTickCount64() - since < 4000) return;
  g_watchdog_done = since;
  INT32 clock = 0;
  if (g_quant_control) safe_read(g_quant_control + 0x48, &clock, sizeof clock);
  logf_("WATCHDOG: %s running for %llu ms (quant clock %d)", g_busy_what, (unsigned long long) (GetTickCount64() - since), (int) clock);
  DWORD busy = g_busy_tid;
  log_stack("busy", busy);
  if (g_main_tid != 0 && g_main_tid != busy) log_stack("main", g_main_tid);
}

static DWORD WINAPI watchdog_thread(LPVOID unused)
{
  (void) unused;
  for (;;) { Sleep(1000); watchdog_check(); }
  return 0;
}

/* ------------------------------------------------------------------ network test */
/* Since 2.0 the mod no longer changes the missions (the menu Save / Load of the host replaced the reinforcement
 * panel buttons): the client only needs is_network_session (the first call of eCmd_autosave::execute). */
static int g_patch_client;
static void find_network_test(int kind)
{
  if (kind != GOH_GAME) return;
  BYTE *fn = NULL;
  int k = scan(SIG_AUTOSAVE_EXEC, COUNT(SIG_AUTOSAVE_EXEC), &fn);
  if (k != 1) { logf_("ERROR: autosave command signature found %d times: menu saves disabled", k); return; }
  g_patch_is_network = (BoolFn) (fn + 0x16 + *(INT32 *) (fn + 0x12));
  g_patch_client = 1;
  logf_("is_network_session +0x%llx", (unsigned long long) ((BYTE *) g_patch_is_network - g_base));
}

static void mod_start(int kind)
{
  find_network_test(kind);
  if (kind == GOH_GAME) {
    install_checkpoint();
    install_save_render_skip();
    install_reload("client", 0);
    install_entity_map_fix();
    install_auto_restart();
    install_host_menu();
  } else {
    /* the dedicated server has no renderer: no save screenshot at all */
    if (install_checkpoint()) { disable_save_screenshot(); disable_screenshot_view(); g_replicate = find_replication(); }
    install_reload("server", 1);
    install_script_threads();
    install_server_requests();
    install_entity_map_fix();
  }
  install_failfast_logger();
  HANDLE th = CreateThread(NULL, 0, watchdog_thread, NULL, 0, NULL);
  if (th) CloseHandle(th);
  th = CreateThread(NULL, 0, steam_prefix_thread, NULL, 0, NULL);
  if (th) CloseHandle(th);
}

GOH_MOD_ENTRY()
