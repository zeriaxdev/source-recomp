// Pont Steam : remplace les exports Steam de libsteam_api.so invité par la
// libsteam_api.dylib officielle de Valve (SDK 1.53a, ARM64), chargée par dlopen
// depuis un chemin local jamais versionné (docs/steam.md). Toute réponse vient du
// vrai client Steam ; une méthode non traduite est un rt_trap nommé.
//
// - Interfaces C++ : l'invité reçoit des mandataires en mémoire invitée,
//   [vtable invitée][handle de l'objet hôte]. Chaque emplacement de vtable est une
//   adresse rt_dynamic_import("Version::Méthode") ; la méthode appelle la fonction
//   « flat » officielle (steam_generated.c, produit par tools/gen_steam.py).
// - Callbacks : SteamAPI_ManualDispatch_* pompe les callbacks hôtes ; les objets
//   CCallbackBase invités (vptr, uint8 flags @4, int m_iCallback @8 ; vtable Run,
//   Run(param, bIOFailure, hCall), GetCallbackSizeBytes) sont appelés par rt_invoke.
//   Les structures de callback sont pack(4) sur Linux comme sur macOS : copie octet
//   pour octet, après contrôle de la taille déclarée par l'objet invité.
// - Breakpad (UseBreakpadCrashHandler, SetMiniDumpComment, WriteMiniDump) : sans
//   effet, journalisé une fois, pour ne pas installer les gestionnaires de signaux
//   de breakpad par-dessus ceux du runtime.
#include "steam.h"
#include "modules.h"
#include <ctype.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

// SHIMS: SteamAPI_InitSafe SteamAPI_Shutdown SteamAPI_RestartAppIfNecessary SteamAPI_RunCallbacks
// SHIMS: SteamAPI_RegisterCallback SteamAPI_UnregisterCallback SteamAPI_RegisterCallResult SteamAPI_UnregisterCallResult
// SHIMS: SteamAPI_GetHSteamPipe SteamAPI_GetHSteamUser SteamAPI_SetTryCatchCallbacks SteamAPI_GetSteamInstallPath
// SHIMS: SteamAPI_UseBreakpadCrashHandler SteamAPI_SetMiniDumpComment SteamAPI_WriteMiniDump
// SHIMS: SteamAPI_ReleaseCurrentThreadMemory SteamAPI_Init SteamAPI_IsSteamRunning
// SHIMS: SteamInternal_ContextInit SteamInternal_CreateInterface SteamInternal_FindOrCreateUserInterface
// SHIMS: SteamInternal_FindOrCreateGameServerInterface SteamInternal_GameServer_Init
// SHIMS: SteamGameServer_Shutdown SteamGameServer_RunCallbacks SteamGameServer_GetHSteamPipe
// SHIMS: SteamGameServer_GetHSteamUser SteamGameServer_GetIPCCallCount
// SHIMS: SteamInternal_SteamAPI_Init SteamInternal_GameServer_Init_V2 SteamAPI_SetBreakpadAppID

#define KIND_INTERFACE 0x5354494du   // 'STIM'
#define OPAQUE_SLOTS 32u             // interfaces absentes du SDK 1.53a (GameCoordinator...)
#define CALLBACK_REGISTERED 0x01u
#define CALLBACK_GAMESERVER 0x02u
#define CALL_COMPLETED 703           // SteamAPICallCompleted_t::k_iCallback

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static void *library;
static char path_buffer[PATH_MAX];
static _Thread_local char message[512];

static uint32_t arg(CPU *c, unsigned i) { return R32(c->esp + 4 + 4 * i); }
static __attribute__((noreturn)) void fail(CPU *c, const char *format, const char *a, const char *b) {
    snprintf(message, sizeof(message), format, a, b);
    rt_trap(c, c->eip, message);
}

// ---------------------------------------------------------------- configuration
static int repository(char *out, size_t size) {
    char exe[PATH_MAX], real[PATH_MAX];
    uint32_t length = sizeof(exe);
    if (_NSGetExecutablePath(exe, &length) || !realpath(exe, real)) return -1;
    char *slash = strrchr(real, '/');
    if (!slash) return -1;
    *slash = 0;                                   // dossier de l'exécutable (build/)
    return snprintf(out, size, "%s/..", real) >= (int)size ? -1 : 0;
}

// Valeur (chaîne ou nombre) d'une clé de premier niveau d'un texte JSON. Les
// clés des sections ("games": {"hl2": {...}}, autre jeu que Portal 2) sont
// ignorées : seules les clés de profondeur 1 comptent, quel que soit leur ordre.
int steam_config_text_value(const char *text, const char *key, char *out, size_t size) {
    int depth = 0;
    size_t key_length = strlen(key);
    for (const char *p = text; *p; ++p) {
        if (*p == '{' || *p == '[') { ++depth; continue; }
        if (*p == '}' || *p == ']') { --depth; continue; }
        if (*p != '"') continue;
        const char *start = ++p;                  // chaîne : clé ou valeur
        while (*p && *p != '"') p += (*p == '\\' && p[1]) ? 2 : 1;
        if (!*p) return 0;
        size_t length = (size_t)(p - start);
        if (depth != 1 || length != key_length || memcmp(start, key, length)) continue;
        const char *q = p + 1;
        while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r') ++q;
        if (*q++ != ':') continue;                // une valeur égale au nom de la clé
        while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r') ++q;
        size_t used = 0;
        if (*q == '"') {
            for (++q; *q && *q != '"' && used + 1 < size; ++q) {
                if (*q == '\\' && q[1]) ++q;
                out[used++] = *q;
            }
            if (*q != '"') return 0;
        } else {
            while ((*q == '-' || (*q >= '0' && *q <= '9')) && used + 1 < size) out[used++] = *q++;
            if (!used) return 0;
        }
        out[used] = 0;
        return 1;
    }
    return 0;
}

// Valeur d'une clé de premier niveau de config/local.json (celles de Portal 2 et
// les clés partagées ; un autre jeu reçoit les siennes de tools/run_game.py ou
// de son lanceur, par l'environnement).
static int config_value(const char *key, char *out, size_t size) {
    char root[PATH_MAX], file[PATH_MAX];
    if (repository(root, sizeof(root)) || snprintf(file, sizeof(file), "%s/config/local.json", root) >= (int)sizeof(file))
        return 0;
    FILE *f = fopen(file, "rb");
    if (!f) return 0;
    char text[16384];
    size_t n = fread(text, 1, sizeof(text) - 1, f);
    fclose(f);
    text[n] = 0;
    return steam_config_text_value(text, key, out, size);
}

const char *steam_dylib_path(void) {
    pthread_mutex_lock(&lock);
    if (!path_buffer[0]) {
        const char *env = getenv("P2_STEAM_API_DYLIB");
        char root[PATH_MAX];
        if (env && *env) snprintf(path_buffer, sizeof(path_buffer), "%s", env);
        else if (!config_value("steam_api_dylib", path_buffer, sizeof(path_buffer)) && !repository(root, sizeof(root)))
            snprintf(path_buffer, sizeof(path_buffer),
                     "%s/../work/downloads/steamworks/steam_api.bundle/Contents/MacOS/libsteam_api.dylib", root);
    }
    pthread_mutex_unlock(&lock);
    return path_buffer;
}

static void *open_library(void) {
    void *handle = __atomic_load_n(&library, __ATOMIC_ACQUIRE);
    if (handle) return handle;
    const char *path = steam_dylib_path();
    handle = *path ? dlopen(path, RTLD_NOW | RTLD_LOCAL) : NULL;
    if (handle) {
        void *expected = NULL;
        if (!__atomic_compare_exchange_n(&library, &expected, handle, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            dlclose(handle); handle = expected;
        }
    }
    return handle;
}

int steam_dylib_available(void) { return open_library() != NULL; }

void *steam_flat(CPU *c, const char *symbol) {
    void *handle = open_library();
    if (!handle) {
        const char *path = steam_dylib_path(), *error = *path ? dlerror() : NULL;
        fail(c, "Steam: cannot load the official libsteam_api.dylib (%s; config key steam_api_dylib): %s",
             *path ? path : "no path", error ? error : *path ? "dlopen failed" : "no path configured");
    }
    void *fn = dlsym(handle, symbol);
    if (!fn) fail(c, "Steam: %s is absent from %s", symbol, steam_dylib_path());
    return fn;
}
#define FLAT(type, name) ((type)steam_flat(c, name))
// Ce que fait la fonction flat de la dylib (ldr x8,[x0]; ldr xN,[x8,#off]; br xN), sans
// dépendre du SDK de la dylib chargée : la disposition est celle de la version demandée.
void *steam_slot(CPU *c, void *self, uint32_t slot) {
    if (!self) rt_trap(c, c->eip, "Steam: method called on a null interface");
    void *fn = (*(void ***)self)[slot];
    if (!fn) rt_trap(c, c->eip, "Steam: empty vtable slot");
    return fn;
}

// ---------------------------------------------------------------- aides du code généré
const char *steam_in_string(CPU *c, uint32_t address) {
    if (!address) return NULL;
    rt_string_length(c, address);
    return GPTR(address);
}
void *steam_out(CPU *c, uint32_t address, uint32_t size) {
    return address ? rt_write_span(c, address, size) : NULL;
}
static uint64_t buffer_size(CPU *c, uint32_t address, int64_t count, uint32_t element) {
    if (address && count < 0) rt_trap(c, c->eip, "Steam: negative buffer size");
    return address ? (uint64_t)count * element : 0;
}
void *steam_in_buffer(CPU *c, uint32_t address, int64_t count, uint32_t element) {
    uint64_t size = buffer_size(c, address, count, element);
    return address ? rt_span(c, address, size) : NULL;
}
void *steam_out_buffer(CPU *c, uint32_t address, int64_t count, uint32_t element) {
    uint64_t size = buffer_size(c, address, count, element);
    return address ? rt_write_span(c, address, size) : NULL;
}
void steam_ret64(CPU *c, uint64_t value) { c->eax = (uint32_t)value; c->edx = (uint32_t)(value >> 32); }
void steam_ret_sret(CPU *c, uint32_t sret, uint64_t value) {
    memcpy(rt_write_span(c, sret, 8), &value, 8);
    c->eax = sret;
}
// Retour de structure i386 Linux : l'appelé dépile le pointeur caché (`ret 4`).
// rt_return ne dépilera que l'adresse de retour : on la remonte d'un mot.
void steam_pop_hidden_pointer(CPU *c) {
    uint32_t return_address = R32(c->esp);
    W32(c->esp + 4, return_address);
    c->esp += 4;
}

// Chaînes rendues par Steam : copie invitée internée (valide pour toute la session).
typedef struct Interned { struct Interned *next; uint32_t guest; char text[]; } Interned;
static Interned *interned[1024];
uint32_t steam_guest_string(CPU *c, const char *value) {
    if (!value) return 0;
    size_t length = strlen(value);
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < length; ++i) hash = (hash ^ (uint8_t)value[i]) * 16777619u;
    pthread_mutex_lock(&lock);
    Interned **bucket = &interned[hash % 1024], *item = *bucket;
    while (item && strcmp(item->text, value)) item = item->next;
    if (!item && length < UINT32_MAX && (item = malloc(sizeof(*item) + length + 1))) {
        item->guest = rt_alloc((uint32_t)length + 1);
        if (!item->guest) { free(item); item = NULL; }
        else {
            memcpy(item->text, value, length + 1);
            memcpy(GPTR(item->guest), value, length + 1);
            item->next = *bucket; *bucket = item;
        }
    }
    uint32_t result = item ? item->guest : 0;
    pthread_mutex_unlock(&lock);
    if (!result) rt_trap(c, c->eip, "Steam: guest string allocation failed");
    return result;
}

// ---------------------------------------------------------------- mandataires d'interface
typedef struct { char *version; uint32_t slots, vtable; } Interface;
static Interface *extra;          // interfaces sans table (au-delà de steam_interface_count)
static size_t extra_count;
static uint32_t *vtables;         // une vtable invitée par interface générée
typedef struct { void *host; uint32_t iface, proxy; } Proxy;
static Proxy *proxies;
static size_t proxy_count, proxy_capacity;

static size_t interface_count(void) { return steam_interface_count + extra_count; }
static const char *interface_version(size_t i) {
    return i < steam_interface_count ? steam_interfaces[i].version : extra[i - steam_interface_count].version;
}
static uint32_t interface_slots(size_t i) {
    return i < steam_interface_count ? steam_interfaces[i].slots : extra[i - steam_interface_count].slots;
}
static uint32_t *interface_vtable(size_t i) {
    return i < steam_interface_count ? &vtables[i] : &extra[i - steam_interface_count].vtable;
}
// Index de l'interface (lock tenu) ; length borne la comparaison, create ajoute une opaque.
static long find_interface(const char *version, size_t length, int create) {
    for (size_t i = 0; i < interface_count(); ++i) {
        const char *v = interface_version(i);
        if (strlen(v) == length && !memcmp(v, version, length)) return (long)i;
    }
    if (!create) return -1;
    Interface *grown = realloc(extra, (extra_count + 1) * sizeof(*grown));
    if (!grown) return -1;
    extra = grown;
    char *copy = strndup(version, length);
    if (!copy) return -1;
    extra[extra_count++] = (Interface){copy, OPAQUE_SLOTS, 0};
    return (long)interface_count() - 1;
}

static int compare_method(const void *key, const void *item) {
    return strcmp((const char *)key, ((const SteamMethodInfo *)item)->name);
}
static const SteamMethodInfo *find_method(const char *name) {
    return bsearch(name, steam_methods, steam_method_count, sizeof(*steam_methods), compare_method);
}

// Vtable invitée de l'interface i (lock tenu).
static uint32_t build_vtable(CPU *c, size_t i) {
    if (!vtables && !(vtables = calloc(steam_interface_count, sizeof(*vtables))))
        rt_trap(c, c->eip, "Steam: out of memory");
    uint32_t *vtable = interface_vtable(i);
    if (*vtable) return *vtable;
    uint32_t slots = interface_slots(i);
    // ISteamGameServer ends with two STEAM_PRIVATE_API methods that have no flat
    // wrapper (slot 42 SetMasterServerHeartbeatInterval_DEPRECATED, slot 43
    // ForceMasterServerHeartbeat_DEPRECATED; Left 4 Dead 2's engine calls the
    // latter). The generated count covers flat wrappers only: two slots are added.
    const char *version = interface_version(i);
    if (!strcmp(version, "SteamGameServer014") || !strcmp(version, "SteamGameServer015")) slots += 2;
    uint32_t table = rt_alloc(slots * 4);
    if (!table) rt_trap(c, c->eip, "Steam: guest vtable allocation failed");
    for (uint32_t s = 0; s < slots; ++s) {
        char name[160];
        snprintf(name, sizeof(name), "%s::slot%u", interface_version(i), s);
        if (i < steam_interface_count)
            for (size_t m = 0; m < steam_method_count; ++m)
                if (steam_methods[m].iface == i && steam_methods[m].slot == s) { snprintf(name, sizeof(name), "%s", steam_methods[m].name); break; }
        uint32_t address = rt_dynamic_import(name);
        if (!address) rt_trap(c, c->eip, "Steam: dynamic import table is full");
        W32(table + 4 * s, address);
    }
    return *vtable = table;
}

uint32_t steam_vtable(CPU *c, const char *version) {
    pthread_mutex_lock(&lock);
    long i = find_interface(version, strlen(version), 1);
    uint32_t table = i < 0 ? 0 : build_vtable(c, (size_t)i);
    pthread_mutex_unlock(&lock);
    return table;
}

uint32_t steam_proxy(CPU *c, void *host, const char *version) {
    if (!host) return 0;
    if (!version) rt_trap(c, c->eip, "Steam: interface without version string");
    pthread_mutex_lock(&lock);
    long i = find_interface(version, strlen(version), 1);
    if (i < 0) { pthread_mutex_unlock(&lock); rt_trap(c, c->eip, "Steam: out of memory"); }
    for (size_t p = 0; p < proxy_count; ++p)
        if (proxies[p].host == host && proxies[p].iface == (uint32_t)i) {
            uint32_t found = proxies[p].proxy; pthread_mutex_unlock(&lock); return found;
        }
    uint32_t table = build_vtable(c, (size_t)i), object = rt_alloc(8), handle = rt_handle_new(host, KIND_INTERFACE);
    if (proxy_count == proxy_capacity) {
        size_t capacity = proxy_capacity ? proxy_capacity * 2 : 64;
        Proxy *grown = realloc(proxies, capacity * sizeof(*grown));
        if (grown) { proxies = grown; proxy_capacity = capacity; }
    }
    if (!object || !handle || proxy_count == proxy_capacity) {
        pthread_mutex_unlock(&lock); rt_trap(c, c->eip, "Steam: proxy allocation failed");
    }
    W32(object, table);
    W32(object + 4, handle);
    proxies[proxy_count++] = (Proxy){host, (uint32_t)i, object};
    pthread_mutex_unlock(&lock);
    return object;
}

void *steam_proxy_host(uint32_t proxy) {
    if (!proxy) return NULL;
    return rt_handle_get(R32(proxy + 4), KIND_INTERFACE);
}

// ------------------------------------------- ISteamMatchmakingServers (server browser)
// Guest C++ response objects (ISteamMatchmaking{Ping,Players,Rules,ServerList}Response):
// the host Steam client only knows arm64 vtables, so each guest object gets a small
// host object whose virtual methods trampoline back into the guest vtable slot through
// rt_invoke (attached as a foreign thread when Steam calls from its own thread).
#define KIND_HLIST 0x484c4953u   // 'HLIS' : HServerListRequest (host pointer) handle
enum { MM_PING = 1, MM_PLAYERS, MM_RULES, MM_LIST };
typedef struct MmResponse {
    void **vtable;
    uint32_t guest;      // guest response object (i386 pointer), 0 = none
    int kind;
} MmResponse;

static CPU *mm_begin(void) { CPU *c = rt_foreign_thread_attach(); rt_guest_enter(); return c; }
static void mm_end(CPU *c) { (void)c; rt_guest_leave(); }
static void mm_send(CPU *c, MmResponse *r, unsigned slot, const uint32_t *args, size_t n) {
    if (!r || !r->guest) return;
    uint32_t vtable = R32(r->guest), fn = vtable ? R32(vtable + 4u * slot) : 0;
    if (!fn) return;
    uint32_t argv[10];
    argv[0] = r->guest;
    for (size_t i = 0; i < n; ++i) argv[i + 1] = args ? args[i] : 0;
    rt_invoke(c, fn, argv, n + 1);
}
// gameserveritem_t: host arm64 layout (size 376, CSteamID aligned 8 at 368) vs
// guest i386 layout (size 372, CSteamID aligned 4 at 364); every other field has
// the same offset on both sides (see mm_ping_responded / GetServerDetails).
static void mm_ping_responded(void *self, const void *server) {
    MmResponse *r = self; CPU *c = mm_begin();
    if (r->guest && server) {
        // translated item in a fresh guest allocation so nested callbacks never alias
        uint32_t item = rt_alloc(372);
        if (item) {
            const uint8_t *h = server; uint8_t *g = rt_write_span(c, item, 372);
            memcpy(g, h, 364); memcpy(g + 364, h + 368, 8);
            uint32_t args[1] = { item };
            mm_send(c, r, 0, args, 1);
            rt_free(item);
        }
    }
    mm_end(c);
}
static void mm_ping_failed(void *self) { MmResponse *r = self; CPU *c = mm_begin(); mm_send(c, r, 1, NULL, 0); mm_end(c); }

static void mm_players_add(void *self, const char *name, int score, float played) {
    MmResponse *r = self; CPU *c = mm_begin();
    if (r->guest) {
        uint32_t args[3]; args[0] = steam_guest_string(c, name ? name : "");
        memcpy(&args[1], &score, 4); memcpy(&args[2], &played, 4);
        mm_send(c, r, 0, args, 3);
    }
    mm_end(c);
}
static void mm_players_failed(void *self) { MmResponse *r = self; CPU *c = mm_begin(); mm_send(c, r, 1, NULL, 0); mm_end(c); }
static void mm_players_done(void *self) { MmResponse *r = self; CPU *c = mm_begin(); mm_send(c, r, 2, NULL, 0); mm_end(c); }

static void mm_rules_responded(void *self, const char *rule, const char *value) {
    MmResponse *r = self; CPU *c = mm_begin();
    if (r->guest) {
        uint32_t args[2] = { steam_guest_string(c, rule ? rule : ""), steam_guest_string(c, value ? value : "") };
        mm_send(c, r, 0, args, 2);
    }
    mm_end(c);
}
static void mm_rules_failed(void *self) { MmResponse *r = self; CPU *c = mm_begin(); mm_send(c, r, 1, NULL, 0); mm_end(c); }
static void mm_rules_done(void *self) { MmResponse *r = self; CPU *c = mm_begin(); mm_send(c, r, 2, NULL, 0); mm_end(c); }

static void mm_list_responded(void *self, void *request, int index) {
    MmResponse *r = self; CPU *c = mm_begin();
    uint32_t args[2] = { rt_handle_find(request, KIND_HLIST), (uint32_t)index };
    mm_send(c, r, 0, args, 2); mm_end(c);
}
static void mm_list_failed(void *self, void *request, int index) {
    MmResponse *r = self; CPU *c = mm_begin();
    uint32_t args[2] = { rt_handle_find(request, KIND_HLIST), (uint32_t)index };
    mm_send(c, r, 1, args, 2); mm_end(c);
}
static void mm_list_done(void *self, void *request, int response) {
    MmResponse *r = self; CPU *c = mm_begin();
    uint32_t args[2] = { rt_handle_find(request, KIND_HLIST), (uint32_t)response };
    mm_send(c, r, 2, args, 2); mm_end(c);
}

static void *const mm_vtable_ping[2] = {(void *)mm_ping_responded, (void *)mm_ping_failed};
static void *const mm_vtable_players[3] = {(void *)mm_players_add, (void *)mm_players_failed, (void *)mm_players_done};
static void *const mm_vtable_rules[3] = {(void *)mm_rules_responded, (void *)mm_rules_failed, (void *)mm_rules_done};
static void *const mm_vtable_list[3] = {(void *)mm_list_responded, (void *)mm_list_failed, (void *)mm_list_done};

// Host response object around a guest response pointer; 0 if guest pointer is null.
static MmResponse *mm_response(uint32_t guest, int kind) {
    MmResponse *r = calloc(1, sizeof(*r));
    if (!r) return NULL;
    r->guest = guest; r->kind = kind;
    r->vtable = (void **)(kind == MM_PING ? mm_vtable_ping : kind == MM_PLAYERS ? mm_vtable_players
                       : kind == MM_RULES ? mm_vtable_rules : mm_vtable_list);
    return r;
}

// MatchMakingKeyValuePair_t ** filters: the SDK struct holds two inline
// 256-byte C strings ({ char m_szKey[256]; char m_szValue[256]; }), NOT
// pointers. The host steamclient also expects that same 512-byte layout, so
// copy the guest strings into host arrays of this shape (passing a host
// {const char *key, *value;} pair made steamclient read a pointer as the key).
typedef struct { char key[256], value[256]; } MmFilter;

// Reads a NUL-terminated string up to 255 bytes into `out` (256 bytes) from a
// guest address, checking each 4 KiB guest page is really readable before
// touching it. Returns 1 when a NUL was copied. Keeps a bad pointer in stale
// stack data from faulting the whole process.
static int mm_read_string(uint32_t address, char out[256]) {
    if (address > UINT32_MAX - 255u) { out[0] = 0; return 0; }
    for (uint32_t done = 0; done < 256; ) {
        uint32_t at = address + done;
        if (!rt_guest_readable(at)) { out[0] = 0; return 0; }
        uint32_t chunk = 256 - done;
        uint32_t page_left = 4096u - (at & 4095u);
        if (chunk > page_left) chunk = page_left;
        const uint8_t *page = GPTR(at);
        const uint8_t *nul = memchr(page, 0, chunk);
        if (nul) {
            uint32_t n = (uint32_t)(nul - page);
            memcpy(out + done, page, n);
            out[done + n] = 0;
            return 1;
        }
        memcpy(out + done, page, chunk);
        done += chunk;
    }
    out[0] = 0;
    return 0;
}

static MmFilter **mm_filters(CPU *c, uint32_t array, uint32_t count, MmFilter **items_out) {
    if (!array || !count) { *items_out = NULL; return NULL; }
    static int trace = -1;
    if (trace < 0) trace = getenv("P2_STEAM_TRACE") != NULL;
    if (count > 64) {
        snprintf(message, sizeof(message), "Steam: RequestServerList: implausible filter count %u", count);
        rt_trap(c, c->eip, message);
    }
    MmFilter *items = calloc(count, sizeof(*items));
    MmFilter **ptrs = calloc(count, sizeof(*ptrs));
    if (!items || !ptrs) { free(items); free(ptrs); *items_out = NULL; return NULL; }
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t slot = array + 4u * i;
        uint32_t pair = 0;
        if (slot >= array && slot <= UINT32_MAX - 3u && rt_guest_readable(slot) && rt_guest_readable(slot + 3u))
            pair = R32(slot);
        int want = pair && pair <= UINT32_MAX - 511u && rt_guest_readable(pair) && rt_guest_readable(pair + 256u);
        int ok = want && mm_read_string(pair, items[i].key) && mm_read_string(pair + 256u, items[i].value);
        if (!ok) {
            items[i].key[0] = 0; items[i].value[0] = 0;
            if (trace && pair)
                fprintf(stderr, "[steam] filters[%u] at %#x: unreadable/non-NUL pair %#x (skipped)\n", i, slot, pair);
        } else if (trace) {
            fprintf(stderr, "[steam] filters[%u] pair=%#x key=\"%s\" value=\"%s\"\n", i, pair, items[i].key, items[i].value);
        }
        ptrs[i] = &items[i];
    }
    *items_out = items;
    return ptrs;
}

// Full ISteamMatchmakingServers002 dispatch (the generated table lacks the response-object
// methods; the others are handled here too because HServerListRequest crosses as a handle).
static int mm_servers_call(CPU *c, const char *name, uint32_t table, long iface) {
    (void)iface;
    if (strncmp(name, "SteamMatchMakingServers002::", 28)) return 0;
    const char *method = name + 28;
    uint32_t object = R32(c->esp + 4), a = c->esp + 8;
    void *host = object && R32(object) == table ? steam_proxy_host(object) : NULL;
    if (!host) { fail(c, "Steam: %s called on an object that is not a SteamMatchMakingServers002 proxy%s", name, ""); return 1; }
    void **methods = *(void ***)host;
    if (!strcmp(method, "PingServer") || !strcmp(method, "PlayerDetails") || !strcmp(method, "ServerRules")) {
        uint32_t ip = R32(a), port = R32(a + 4) & 0xffffu, guest_response = R32(a + 8);
        MmResponse *r = mm_response(guest_response, method[0] == 'P' && method[1] == 'i' ? MM_PING : method[0] == 'P' ? MM_PLAYERS : MM_RULES);
        if (!r) { fail(c, "Steam: out of host memory%s%s", "", ""); return 1; }
        unsigned slot = method[0] == 'S' ? 15u : (method[1] == 'i' ? 13u : 14u);
        typedef int32_t (*Query)(void *, uint32_t, uint16_t, void *);
        c->eax = (uint32_t)((Query)methods[slot])(host, ip, (uint16_t)port, r);
        return 1;
    }
    if (!strcmp(method, "RequestLANServerList")) {
        MmResponse *r = mm_response(R32(a + 4), MM_LIST);
        if (!r) { fail(c, "Steam: out of host memory%s%s", "", ""); return 1; }
        typedef void *(*Req)(void *, uint32_t, void *);
        void *req = ((Req)methods[1])(host, R32(a), r);
        c->eax = req ? rt_handle_new(req, KIND_HLIST) : 0;
        return 1;
    }
    if (!strncmp(method, "Request", 7) && strstr(method, "ServerList")) {
        // 0 internet, 2 friends, 3 favorites, 4 history, 5 spectator : (appid, filters, n, response)
        unsigned slot = !strcmp(method, "RequestInternetServerList") ? 0u : !strcmp(method, "RequestFriendsServerList") ? 2u
                     : !strcmp(method, "RequestFavoritesServerList") ? 3u : !strcmp(method, "RequestHistoryServerList") ? 4u : 5u;
        MmFilter *items = NULL;
        MmFilter **filters = mm_filters(c, R32(a + 4), R32(a + 8), &items);
        MmResponse *r = mm_response(R32(a + 12), MM_LIST);
        if (!r) { free(items); free(filters); fail(c, "Steam: out of host memory%s%s", "", ""); return 1; }
        typedef void *(*Req)(void *, uint32_t, MmFilter **, uint32_t, void *);
        void *req = ((Req)methods[slot])(host, R32(a), filters, R32(a + 8), r);
        free(items); free(filters);
        c->eax = req ? rt_handle_new(req, KIND_HLIST) : 0;
        return 1;
    }
    if (!strcmp(method, "GetServerDetails")) {
        uint32_t handle = R32(a); int32_t index = (int32_t)R32(a + 4);
        void *req = rt_handle_get(handle, KIND_HLIST);
        if (!req) { c->eax = 0; return 1; }
        typedef const void *(*Get)(void *, void *, int32_t);
        const void *item = ((Get)methods[7])(host, req, index);
        if (!item) { c->eax = 0; return 1; }
        uint32_t guest = rt_alloc(372);
        if (guest) {
            const uint8_t *h = item; uint8_t *g = rt_write_span(c, guest, 372);
            memcpy(g, h, 364); memcpy(g + 364, h + 368, 8);
        }
        c->eax = guest;
        return 1;
    }
    if (!strcmp(method, "ReleaseRequest")) {
        uint32_t handle = R32(a);
        void *req = rt_handle_get(handle, KIND_HLIST);
        if (req) { typedef void (*Rel)(void *, void *); ((Rel)methods[6])(host, req); }
        c->eax = 0;
        return 1;
    }
    if (!strcmp(method, "RefreshQuery") || !strcmp(method, "IsRefreshing") || !strcmp(method, "GetServerCount") || !strcmp(method, "RefreshServer")) {
        void *req = rt_handle_get(R32(a), KIND_HLIST);
        if (!req) { c->eax = 0; return 1; }
        if (!strcmp(method, "RefreshQuery")) { typedef void (*F)(void *, void *); ((F)methods[9])(host, req); }
        else if (!strcmp(method, "IsRefreshing")) { typedef bool (*F)(void *, void *); c->eax = ((F)methods[10])(host, req) ? 1u : 0u; }
        else if (!strcmp(method, "GetServerCount")) { typedef int (*F)(void *, void *); c->eax = (uint32_t)((F)methods[11])(host, req); }
        else { typedef void (*F)(void *, void *, int); ((F)methods[12])(host, req, (int)R32(a + 4)); }
        return 1;
    }
    if (!strcmp(method, "CancelQuery") || !strcmp(method, "CancelServerQuery")) {
        typedef uint32_t (*F)(void *, int32_t);
        c->eax = ((F)methods[!strcmp(method, "CancelQuery") ? 8 : 16])(host, (int32_t)R32(a));
        return 1;
    }
    return 0;
}

// Interfaces absentes de l'API flat mais servies par steamclient : appel de la
// méthode virtuelle de l'objet hôte (ABI C++ ARM64 : this en premier argument).
// ISteamGameCoordinator001 : SendMessage, IsMessageAvailable, RetrieveMessage.
static int virtual_bridge(CPU *c, const char *name, uint32_t table, long iface) {
    unsigned slot;
    // Digital, analog and motion data: SteamInput006 slots 17, 21, 29 (Half-Life 2),
    // SteamController008 slots 12, 15, 20 (Portal 2, called once Steam reports a
    // controller); no flat function in SDK 1.53a for the latter.
    static const struct { const char *name; unsigned digital, analog, motion; } by_value[] = {
        {"SteamInput006::slot", 17, 21, 29}, {"SteamController008::slot", 12, 15, 20},
    };
    for (size_t i = 0; i < sizeof(by_value) / sizeof(by_value[0]); ++i) {
        size_t prefix = strlen(by_value[i].name);
        if (strncmp(name, by_value[i].name, prefix)) continue;
        char *end;
        unsigned long which = strtoul(name + prefix, &end, 10);
        if (*end || (which != by_value[i].digital && which != by_value[i].analog && which != by_value[i].motion)) break;
        // These structures are returned by value. C++ i386 uses a
        // hidden result pointer even for the two-byte digital result; ARM64
        // uses its own structure-return ABI. The compiler translates the host
        // call when the function pointer has the actual return type.
        typedef struct __attribute__((packed)) { uint8_t state, active; } Digital;
        typedef struct __attribute__((packed)) { int32_t mode; float x, y; uint8_t active; } Analog;
        typedef struct { float value[10]; } Motion;
        uint32_t out = arg(c, 0), object = arg(c, 1), a = c->esp + 12;
        void *host = object && R32(object) == table ? steam_proxy_host(object) : NULL;
        if (!host) fail(c, "Steam: %s called on an object that is not a %s proxy", name, interface_version((size_t)iface));
        uint64_t pad = R64(a);
        void **methods = *(void ***)host;
        if (which == by_value[i].digital) {
            typedef Digital (*Fn)(void *, uint64_t, uint64_t);
            Digital value = ((Fn)methods[which])(host, pad, R64(a + 8));
            memcpy(rt_write_span(c, out, sizeof(value)), &value, sizeof(value));
        } else if (which == by_value[i].analog) {
            typedef Analog (*Fn)(void *, uint64_t, uint64_t);
            Analog value = ((Fn)methods[which])(host, pad, R64(a + 8));
            memcpy(rt_write_span(c, out, sizeof(value)), &value, sizeof(value));
        } else {
            typedef Motion (*Fn)(void *, uint64_t);
            Motion value = ((Fn)methods[which])(host, pad);
            memcpy(rt_write_span(c, out, sizeof(value)), &value, sizeof(value));
        }
        c->eax = out;
        steam_pop_hidden_pointer(c);
        return 1;
    }
    if (!strcmp(name, "SteamClient017::GetISteamUnifiedMessages")) {
        // ISteamUnifiedMessages (SDK 1.40, Portal Stories: Mel) was removed from
        // later SDKs, so it has no flat function: slot 24 of the client, same
        // arguments as the other GetISteam* accessors (hUser, hPipe, version).
        uint32_t object = R32(c->esp + 4), args = c->esp + 8;
        void *host = object && R32(object) == table ? steam_proxy_host(object) : NULL;
        if (!host) fail(c, "Steam: %s called on an object that is not a %s proxy", name, interface_version((size_t)iface));
        const char *version = steam_in_string(c, R32(args + 8));
        typedef void *(*Get)(void *, int32_t, int32_t, const char *);
        void *result = ((Get)(*(void ***)host)[24])(host, (int32_t)R32(args), (int32_t)R32(args + 4), version);
        c->eax = steam_proxy(c, result, version);
        return 1;
    }
    if (!strcmp(name, "SteamUtils010::slot7") || !strcmp(name, "SteamUtils009::GetCSERIPPort")) {
        // GetCSERIPPort(uint32 *ip, uint16 *port) -> bool : obsolète, sans
        // fonction flat, toujours dans la vtable du client (lu au chargement de carte),
        // au même emplacement 7 dans SteamUtils009 (Portal Stories: Mel).
        uint32_t object = R32(c->esp + 4), args = c->esp + 8;
        void *host = object && R32(object) == table ? steam_proxy_host(object) : NULL;
        if (!host) fail(c, "Steam: %s called on an object that is not a %s proxy", name, interface_version((size_t)iface));
        typedef bool (*Get)(void *, uint32_t *, uint16_t *);
        c->eax = ((Get)(*(void ***)host)[7])(host, steam_out(c, R32(args), 4), steam_out(c, R32(args + 4), 2)) ? 1u : 0u;
        return 1;
    }
    if (!strncmp(name, "STEAMREMOTESTORAGE_INTERFACE_VERSION016::", 41)) {
        // Publication Workshop du Puzzle Maker : PublishWorkshopFile (slot 30) n'a
        // pas de fonction flat ; UpdatePublishedFileTags (37),
        // EnumerateUserSharedWorkshopFiles (49) et EnumeratePublishedWorkshopFiles
        // (53) prennent des SteamParamStringArray_t que le générateur ne traduit
        // pas. Ordre des slots : isteamremotestorage.h (SDK 1.53a), recoupé avec
        // les slots des fonctions flat voisines (29, 31, 38, 52, 54).
        const char *method = name + 41;
        unsigned which = !strcmp(method, "slot30") ? 30 : !strcmp(method, "UpdatePublishedFileTags") ? 37 :
                         !strcmp(method, "EnumerateUserSharedWorkshopFiles") ? 49 :
                         !strcmp(method, "EnumeratePublishedWorkshopFiles") ? 53 : 0;
        if (!which) return 0;
        uint32_t object = R32(c->esp + 4), a = c->esp + 8;
        void *host = object && R32(object) == table ? steam_proxy_host(object) : NULL;
        if (!host) fail(c, "Steam: %s called on an object that is not a %s proxy", name, interface_version((size_t)iface));
        void *fn = (*(void ***)host)[which];
        // SteamParamStringArray_t i386 { const char **m_ppStrings; int32 m_nNumStrings; }
        typedef struct { const char **strings; int32_t count; } Strings;
        Strings arrays[2]; const char *items[2][64];
        #define Q(o) ((uint64_t)R32(a + (o)) | (uint64_t)R32(a + (o) + 4) << 32)
        #define S(o) steam_in_string(c, R32(a + (o)))
        #define TAGS(o, k) ({ uint32_t p_ = R32(a + (o)); Strings *r_ = NULL; \
            if (p_) { uint32_t list_ = R32(p_); int32_t n_ = (int32_t)R32(p_ + 4); \
                if (n_ < 0 || n_ > 64) fail(c, "Steam: %s: invalid tag count%s", name, ""); \
                for (int32_t i_ = 0; i_ < n_; ++i_) items[k][i_] = steam_in_string(c, R32(list_ + 4 * (uint32_t)i_)); \
                arrays[k] = (Strings){n_ ? items[k] : NULL, n_}; r_ = &arrays[k]; } r_; })
        switch (which) {
        case 30: { // PublishWorkshopFile(file, preview, consumerApp, title, description, visibility, tags, type)
            typedef uint64_t (*T)(void *, const char *, const char *, uint32_t, const char *, const char *, int32_t, Strings *, int32_t);
            steam_ret64(c, ((T)fn)(host, S(0), S(4), R32(a + 8), S(12), S(16), (int32_t)R32(a + 20), TAGS(24, 0), (int32_t)R32(a + 28)));
            break; }
        case 37: { // UpdatePublishedFileTags(updateHandle, tags) -> bool
            typedef bool (*T)(void *, uint64_t, Strings *);
            c->eax = ((T)fn)(host, Q(0), TAGS(8, 0)) ? 1u : 0u;
            break; }
        case 49: { // EnumerateUserSharedWorkshopFiles(CSteamID, start, requiredTags, excludedTags)
            typedef uint64_t (*T)(void *, uint64_t, uint32_t, Strings *, Strings *);
            steam_ret64(c, ((T)fn)(host, Q(0), R32(a + 8), TAGS(12, 0), TAGS(16, 1)));
            break; }
        default: { // EnumeratePublishedWorkshopFiles(type, start, count, days, tags, userTags)
            typedef uint64_t (*T)(void *, int32_t, uint32_t, uint32_t, uint32_t, Strings *, Strings *);
            steam_ret64(c, ((T)fn)(host, (int32_t)R32(a), R32(a + 4), R32(a + 8), R32(a + 12), TAGS(16, 0), TAGS(20, 1)));
            break; }
        }
        #undef Q
        #undef S
        #undef TAGS
        return 1;
    }
    if (sscanf(name, "SteamGameStats001::slot%u", &slot) == 1 && slot <= 12) {
        // ISteamGameStats001 (isteamgamestats.h, SDK historique ; ordre vérifié
        // pour GetNewSession au site d'appel de client.so). uint64 invités = 2 mots.
        uint32_t object = R32(c->esp + 4), a = c->esp + 8;
        void *host = object && R32(object) == table ? steam_proxy_host(object) : NULL;
        if (!host) fail(c, "Steam: %s called on an object that is not a %s proxy", name, interface_version((size_t)iface));
        void *fn = (*(void ***)host)[slot];
        #define Q(o) ((uint64_t)R32(a + (o)) | (uint64_t)R32(a + (o) + 4) << 32)
        #define S(o) steam_in_string(c, R32(a + (o)))
        #define F(o) ({ uint32_t bits_ = R32(a + (o)); float f_; memcpy(&f_, &bits_, 4); f_; })
        switch (slot) {
        case 0: { typedef uint64_t (*T)(void *, int8_t, uint64_t, int32_t, uint32_t);   // GetNewSession
            steam_ret64(c, ((T)fn)(host, (int8_t)R32(a), Q(4), (int32_t)R32(a + 12), R32(a + 16))); break; }
        case 1: { typedef uint64_t (*T)(void *, uint64_t, uint32_t, int32_t);           // EndSession
            steam_ret64(c, ((T)fn)(host, Q(0), R32(a + 8), (int32_t)R32(a + 12))); break; }
        case 2: case 8: { typedef int32_t (*T)(void *, uint64_t, const char *, int32_t); // Add{Session,Row}AttributeInt
            c->eax = (uint32_t)((T)fn)(host, Q(0), S(8), (int32_t)R32(a + 12)); break; }
        case 3: case 9: { typedef int32_t (*T)(void *, uint64_t, const char *, const char *); // ...String
            c->eax = (uint32_t)((T)fn)(host, Q(0), S(8), S(12)); break; }
        case 4: case 10: { typedef int32_t (*T)(void *, uint64_t, const char *, float);  // ...Float
            c->eax = (uint32_t)((T)fn)(host, Q(0), S(8), F(12)); break; }
        case 5: { typedef int32_t (*T)(void *, uint64_t *, uint64_t, const char *);      // AddNewRow
            uint64_t row = 0; uint32_t out = R32(a);
            c->eax = (uint32_t)((T)fn)(host, out ? &row : NULL, Q(4), S(12));
            if (out) { W32(out, (uint32_t)row); W32(out + 4, (uint32_t)(row >> 32)); }
            break; }
        case 6: case 7: { typedef int32_t (*T)(void *, uint64_t);                        // CommitRow, CommitOutstandingRows
            c->eax = (uint32_t)((T)fn)(host, Q(0)); break; }
        default: { typedef int32_t (*T)(void *, uint64_t, const char *, int64_t);        // Add{Session,Row}AttributeInt64
            c->eax = (uint32_t)((T)fn)(host, Q(0), S(8), (int64_t)Q(12)); break; }
        }
        #undef Q
        #undef S
        #undef F
        return 1;
    }
    if ((!strncmp(name, "SteamGameServer014::slot", 24) || !strncmp(name, "SteamGameServer015::slot", 24)) &&
        sscanf(name + 24, "%u", &slot) == 1 && (slot == 42 || slot == 43)) {
        // STEAM_PRIVATE_API methods without flat wrapper (see build_vtable):
        // 42 SetMasterServerHeartbeatInterval_DEPRECATED(int), 43 ForceMasterServerHeartbeat_DEPRECATED().
        uint32_t object = R32(c->esp + 4), a = c->esp + 8;
        void *host = object && R32(object) == table ? steam_proxy_host(object) : NULL;
        if (!host) fail(c, "Steam: %s called on an object that is not a %s proxy", name, interface_version((size_t)iface));
        void **methods = *(void ***)host;
        if (slot == 42) { typedef void (*T)(void *, int32_t); ((T)methods[42])(host, (int32_t)R32(a)); }
        else { typedef void (*T)(void *); ((T)methods[43])(host); }
        return 1;
    }
    if (!strcmp(name, "SteamUser021::GetAvailableVoice")) {
        // EVoiceResult GetAvailableVoice(uint32 *pcbCompressed, uint32 *pcbUncompressed_Deprecated, uint32 nRate):
        // called when a lobby with voice chat initializes. Out pointers are raw uint32.
        uint32_t object = R32(c->esp + 4), a = c->esp + 8;
        void *host = object && R32(object) == table ? steam_proxy_host(object) : NULL;
        if (!host) fail(c, "Steam: %s called on an object that is not a %s proxy", name, interface_version((size_t)iface));
        uint32_t pcompressed = R32(a), puncompressed = R32(a + 4), compressed = 0, uncompressed = 0;
        typedef int32_t (*T)(void *, uint32_t *, uint32_t *, uint32_t);
        int32_t result = ((T)(*(void ***)host)[9])(host, pcompressed ? &compressed : NULL,
                                                    puncompressed ? &uncompressed : NULL, R32(a + 8));
        if (pcompressed) memcpy(rt_write_span(c, pcompressed, 4), &compressed, 4);
        if (puncompressed) memcpy(rt_write_span(c, puncompressed, 4), &uncompressed, 4);
        c->eax = (uint32_t)result;
        return 1;
    }
    if (!strcmp(name, "SteamUser021::GetVoice")) {
        // EVoiceResult GetVoice(bool bWantCompressed, void *pDest, uint32 cbDest, uint32 *pnWritten,
        //   bool bWantUncompressed, void *pUncompDest, uint32 cbUncompDest, uint32 *pnUncompWritten):
        uint32_t object = R32(c->esp + 4), a = c->esp + 8;
        void *host = object && R32(object) == table ? steam_proxy_host(object) : NULL;
        if (!host) fail(c, "Steam: %s called on an object that is not a %s proxy", name, interface_version((size_t)iface));
        uint32_t dest = R32(a + 4), cbDest = R32(a + 8), pwritten = R32(a + 12);
        uint32_t undest = R32(a + 20), cbUn = R32(a + 24), punwritten = R32(a + 28);
        uint32_t written = 0, unwritten = 0;
        typedef int32_t (*T)(void *, bool, void *, uint32_t, uint32_t *, bool, void *, uint32_t, uint32_t *);
        int32_t result = ((T)(*(void ***)host)[10])(host, R8(a) != 0,
            dest && cbDest ? GPTR(dest) : NULL, cbDest, pwritten ? &written : NULL,
            R8(a + 16) != 0, undest && cbUn ? GPTR(undest) : NULL, cbUn, punwritten ? &unwritten : NULL);
        if (pwritten) memcpy(rt_write_span(c, pwritten, 4), &written, 4);
        if (punwritten) memcpy(rt_write_span(c, punwritten, 4), &unwritten, 4);
        c->eax = (uint32_t)result;
        return 1;
    }
    if (!strcmp(name, "SteamNetworking006::GetP2PSessionState")) {
        // bool GetP2PSessionState(CSteamID steamIDRemote, P2PSessionState_t *pConnectionState);
        // The struct is 20 bytes of flags/ints/uint32/uint16, same layout on both sides.
        uint32_t object = R32(c->esp + 4), a = c->esp + 8;
        void *host = object && R32(object) == table ? steam_proxy_host(object) : NULL;
        if (!host) fail(c, "Steam: %s called on an object that is not a %s proxy", name, interface_version((size_t)iface));
        typedef struct { uint8_t active, connecting, error, relay; int32_t bytes, packets; uint32_t ip; uint16_t port; uint16_t pad; } P2PSessionState;
        P2PSessionState state; memset(&state, 0, sizeof(state));
        uint32_t out = R32(a + 8);
        uint64_t remote = R64(a);
        typedef bool (*T)(void *, uint64_t, P2PSessionState *);
        bool ok = ((T)(*(void ***)host)[6])(host, remote, out ? &state : NULL);
        if (ok && out) memcpy(rt_write_span(c, out, 20), &state, 20);
        c->eax = ok ? 1u : 0u;
        return 1;
    }
    if (!strcmp(name, "SteamNetworking006::GetSocketInfo")) {
        // bool GetSocketInfo(SNetSocket_t hSocket, CSteamID *pSteamIDRemote,
        //   int *peSocketStatus, SteamIPAddress_t *punIPRemote, uint16 *punPortRemote);
        // SDK 1.53a: five arguments (the old 3-arg form crashed on a bogus out pointer).
        uint32_t object = R32(c->esp + 4), a = c->esp + 8;
        void *host = object && R32(object) == table ? steam_proxy_host(object) : NULL;
        if (!host) fail(c, "Steam: %s called on an object that is not a %s proxy", name, interface_version((size_t)iface));
        typedef struct __attribute__((packed)) { int32_t type; uint8_t ip[16]; } SteamIPAddress;
        uint32_t g_id = R32(a + 4), g_status = R32(a + 8), g_ip = R32(a + 12), g_port = R32(a + 16);
        uint64_t id = 0; int32_t status = 0; SteamIPAddress ip; memset(&ip, 0, sizeof(ip)); uint16_t port = 0;
        typedef bool (*T)(void *, uint32_t, uint64_t *, int32_t *, SteamIPAddress *, uint16_t *);
        bool ok = ((T)(*(void ***)host)[18])(host, R32(a), g_id ? &id : NULL, g_status ? &status : NULL,
                                             g_ip ? &ip : NULL, g_port ? &port : NULL);
        if (ok) {
            if (g_id) memcpy(rt_write_span(c, g_id, 8), &id, 8);
            if (g_status) memcpy(rt_write_span(c, g_status, 4), &status, 4);
            if (g_ip) memcpy(rt_write_span(c, g_ip, 20), &ip, 20);
            if (g_port) memcpy(rt_write_span(c, g_port, 2), &port, 2);
        }
        c->eax = ok ? 1u : 0u;
        return 1;
    }
    if (!strcmp(name, "SteamNetworking006::GetListenSocketInfo")) {
        // bool GetListenSocketInfo(SNetListenSocket_t hListenSocket, SteamIPAddress_t *pnIP, uint16 *pnPort);
        uint32_t object = R32(c->esp + 4), a = c->esp + 8;
        void *host = object && R32(object) == table ? steam_proxy_host(object) : NULL;
        if (!host) fail(c, "Steam: %s called on an object that is not a %s proxy", name, interface_version((size_t)iface));
        typedef struct __attribute__((packed)) { int32_t type; uint8_t ip[16]; } SteamIPAddress;
        SteamIPAddress ip; memset(&ip, 0, sizeof(ip)); uint16_t port = 0;
        typedef bool (*T)(void *, uint32_t, SteamIPAddress *, uint16_t *);
        bool ok = ((T)(*(void ***)host)[19])(host, R32(a), R32(a + 4) ? &ip : NULL, R32(a + 8) ? &port : NULL);
        if (ok) {
            if (R32(a + 4)) memcpy(rt_write_span(c, R32(a + 4), 20), &ip, 20);
            if (R32(a + 8)) memcpy(rt_write_span(c, R32(a + 8), 2), &port, 2);
        }
        c->eax = ok ? 1u : 0u;
        return 1;
    }
    if (sscanf(name, "SteamNetworking006::slot%u", &slot) == 1 && slot == 8) {
        // CreateListenSocket(int nVirtualP2PPort, SteamIPAddress_t nIP, uint16 nPort, bool bAllowUseOfPacketRelay):
        // absent from the generated table because of the by-value SteamIPAddress_t (20 bytes, SDK 1.53a).
        // Left 4 Dead 2 calls it while setting up P2P networking (engine.so 0x12d7c8e7).
        uint32_t object = R32(c->esp + 4), a = c->esp + 8;
        void *host = object && R32(object) == table ? steam_proxy_host(object) : NULL;
        if (!host) fail(c, "Steam: %s called on an object that is not a %s proxy", name, interface_version((size_t)iface));
        typedef struct __attribute__((packed)) { uint64_t ip0, ip1; int32_t type; } SteamIPAddress_t;
        SteamIPAddress_t ip; memcpy(&ip, rt_span(c, a + 4, 20), 20);
        uint16_t port = (uint16_t)(R8(a + 24) | (R8(a + 25) << 8));
        typedef uint32_t (*T)(void *, int32_t, SteamIPAddress_t, uint16_t, bool);
        void *fn = (*(void ***)host)[8];
        c->eax = ((T)fn)(host, (int32_t)R32(a), ip, port, R8(a + 28) != 0);
        return 1;
    }
    if (sscanf(name, "STEAMTIMELINE_INTERFACE_V001::slot%u", &slot) == 1 && slot <= 3) {
        // ISteamTimeline001 (first Timeline ABI, 2024) asked by Left 4 Dead 2's
        // guest libsteam_api.so through SteamInternal_FindOrCreateUserInterface:
        // no flat function in the SDK 1.53a dylib, the object comes from Steam client.
        // 0 SetTimelineStateDescription(const char *, float), 1 ClearTimelineStateDescription(float),
        // 2 AddTimelineEvent(title, description, icon, priority, start, duration, clip),
        // 3 SetTimelineGameMode(uint32).
        uint32_t object = R32(c->esp + 4), a = c->esp + 8;
        void *host = object && R32(object) == table ? steam_proxy_host(object) : NULL;
        if (!host) fail(c, "Steam: %s called on an object that is not a %s proxy", name, interface_version((size_t)iface));
        void *fn = (*(void ***)host)[slot];
        #define TF(o) ({ uint32_t bits_ = R32(a + (o)); float f_; memcpy(&f_, &bits_, 4); f_; })
        if (slot == 3) { typedef void (*T)(void *, uint32_t); ((T)fn)(host, R32(a)); }
        else if (slot == 0) { typedef void (*T)(void *, const char *, float); ((T)fn)(host, steam_in_string(c, R32(a)), TF(4)); }
        else if (slot == 1) { typedef void (*T)(void *, float); ((T)fn)(host, TF(0)); }
        else {
            typedef void (*T)(void *, const char *, const char *, const char *, uint32_t, float, float, uint32_t);
            ((T)fn)(host, steam_in_string(c, R32(a)), steam_in_string(c, R32(a + 4)), steam_in_string(c, R32(a + 8)),
                    R32(a + 12), TF(16), TF(20), R32(a + 24));
        }
        #undef TF
        return 1;
    }
    if (sscanf(name, "SteamGameCoordinator001::slot%u", &slot) != 1 || slot > 2) return 0;
    uint32_t object = R32(c->esp + 4), args = c->esp + 8;
    void *host = object && R32(object) == table ? steam_proxy_host(object) : NULL;
    if (!host) fail(c, "Steam: %s called on an object that is not a %s proxy", name, interface_version((size_t)iface));
    void **methods = *(void ***)host;
    if (slot == 0) {
        typedef int32_t (*Send)(void *, uint32_t, const void *, uint32_t);
        uint32_t size = R32(args + 8);
        c->eax = (uint32_t)((Send)methods[0])(host, R32(args), steam_in_buffer(c, R32(args + 4), size, 1), size);
    } else if (slot == 1) {
        typedef bool (*Available)(void *, uint32_t *);
        c->eax = ((Available)methods[1])(host, steam_out(c, R32(args), 4)) ? 1u : 0u;
    } else {
        typedef int32_t (*Retrieve)(void *, uint32_t *, void *, uint32_t, uint32_t *);
        uint32_t capacity = R32(args + 8);
        c->eax = (uint32_t)((Retrieve)methods[2])(host, steam_out(c, R32(args), 4),
                                                  steam_out_buffer(c, R32(args + 4), capacity, 1), capacity,
                                                  steam_out(c, R32(args + 12), 4));
    }
    return 1;
}

// Appel invité d'un emplacement de vtable : "Version::Méthode" ou "Version::slotN".
static int method_shim(CPU *c, const char *name) {
    const char *separator = strstr(name, "::");
    if (!separator) return 0;
    pthread_mutex_lock(&lock);
    long iface = find_interface(name, (size_t)(separator - name), 0);
    uint32_t table = iface < 0 || ((size_t)iface < steam_interface_count && !vtables) ? 0 : *interface_vtable((size_t)iface);
    pthread_mutex_unlock(&lock);
    if (iface < 0) return 0;
    static int trace = -1; if (trace < 0) trace = getenv("P2_STEAM_TRACE") != NULL;
    if (trace && (strstr(name, "Lobby") || strstr(name, "ServerList") || strstr(name, "Ping") || strstr(name, "Server") || (strstr(name, "RemoteStore") || strstr(name, "REMOTESTORAGE") || strstr(name, "RemoteStorage")))) fprintf(stderr, "[steam] call %s\n", name);
    if (mm_servers_call(c, name, table, iface)) return 1;
    const SteamMethodInfo *m = find_method(name);
    if ((!m || !m->fn) && virtual_bridge(c, name, table, iface)) return 1;
    if (!m) fail(c, "Steam: %s has no flat function in SDK 1.53a%s", name, "");
    if (!m->fn) {
        snprintf(message, sizeof(message), "Steam: %s (vtable slot %u) is not bridged: %s", name, m->slot, m->why);
        rt_trap(c, c->eip, message);
    }
    uint32_t sret = 0, self = c->esp + 4;
    if (m->sret) { sret = R32(self); self += 4; }
    uint32_t object = R32(self);
    void *host = object && R32(object) == table ? steam_proxy_host(object) : NULL;
    if (!host) fail(c, "Steam: %s called on an object that is not a %s proxy", name, interface_version((size_t)iface));
    uint32_t ta0 = R32(self + 4), ta1 = R32(self + 8), ta2 = R32(self + 12);
    m->fn(c, host, self + 4, sret);
    if (trace && (strstr(name, "Auth") || strstr(name, "Ticket") || strstr(name, "SteamID")))
        fprintf(stderr, "[steam] %s(%#x,%#x,%#x) -> %#x:%#x\n", name, ta0, ta1, ta2, c->eax, c->edx);
    if (trace && strstr(name, "GetAuthSessionTicket") && ta0 && ta2) {
        const unsigned char *b = GPTR(ta0);
        fprintf(stderr, "[steam] ticket size=%u bytes=%02x%02x%02x%02x%02x%02x%02x%02x\n", R32(ta2), b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7]);
    }
    if (trace && strstr(name, "BeginAuthSession") && ta0) {
        const unsigned char *b = GPTR(ta0);
        fprintf(stderr, "[steam] authin size=%u bytes=%02x%02x%02x%02x%02x%02x%02x%02x\n", ta1, b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7]);
    }
    if (trace && strstr(name, "CreateLobby")) fprintf(stderr, "[steam] CreateLobby returned %#x:%#x\n", c->eax, c->edx);
    if (m->sret) steam_pop_hidden_pointer(c);
    return 1;
}

// ---------------------------------------------------------------- contextes d'accesseurs
// SteamInternal_ContextInit(data) : data = {pFn, compteur, contexte...}. Le vrai
// compteur est tenu par la dylib : on lui passe un double hôte par bloc invité, et
// s'il appelle son pFn, on appelle le pFn invité sur le contexte invité.
typedef struct { void (*fn)(void *); uintptr_t counter; void *context[32]; } HostContext;
typedef struct { uint32_t guest; HostContext *host; } ContextPair;
static ContextPair *contexts;
static size_t context_count;
static _Thread_local int context_refresh;
static void host_context_fn(void *context) { (void)context; context_refresh = 1; }

static uint32_t context_init(CPU *c, uint32_t data) {
    rt_span(c, data, 12);
    pthread_mutex_lock(&lock);
    HostContext *host = NULL;
    for (size_t i = 0; i < context_count && !host; ++i) if (contexts[i].guest == data) host = contexts[i].host;
    if (!host) {
        ContextPair *grown = realloc(contexts, (context_count + 1) * sizeof(*grown));
        if (grown) contexts = grown;
        if (grown && (host = calloc(1, sizeof(*host)))) {
            host->fn = host_context_fn;
            contexts[context_count++] = (ContextPair){data, host};
        }
    }
    pthread_mutex_unlock(&lock);
    if (!host) rt_trap(c, c->eip, "Steam: out of memory");
    context_refresh = 0;
    FLAT(void *(*)(void *), "SteamInternal_ContextInit")(host);
    if (context_refresh) {
        uint32_t context = data + 8;
        rt_invoke(c, R32(data), &context, 1);
        W32(data + 4, (uint32_t)host->counter);
    }
    return data + 8;
}

// ---------------------------------------------------------------- callbacks
typedef struct { uint32_t object; int32_t id; } Registered;
typedef struct { uint32_t object; uint64_t call; } Pending;
static Registered *callbacks;
static size_t callback_count, callback_capacity;
static Pending *results;
static size_t result_count, result_capacity;
static int dispatching[2];
static int manual_dispatch;

static int grow(void **items, size_t *capacity, size_t count, size_t size) {
    if (count < *capacity) return 0;
    size_t next = *capacity ? *capacity * 2 : 32;
    void *grown = realloc(*items, next * size);
    if (!grown) return -1;
    *items = grown; *capacity = next;
    return 0;
}

static void register_callback(CPU *c, uint32_t object, int32_t id) {
    rt_write_span(c, object, 12);
    W8(object + 4, R8(object + 4) | CALLBACK_REGISTERED);
    W32(object + 8, (uint32_t)id);
    pthread_mutex_lock(&lock);
    size_t i = 0;
    while (i < callback_count && callbacks[i].object != object) ++i;
    if (i == callback_count && grow((void **)&callbacks, &callback_capacity, callback_count, sizeof(*callbacks))) {
        pthread_mutex_unlock(&lock); rt_trap(c, c->eip, "Steam: out of memory");
    }
    callbacks[i] = (Registered){object, id};
    if (getenv("P2_STEAM_TRACE")) fprintf(stderr, "[steam] register callback id=%d object=%#x\n", id, object);
    if (i == callback_count) ++callback_count;
    pthread_mutex_unlock(&lock);
}
static void unregister_callback(CPU *c, uint32_t object) {
    rt_write_span(c, object, 12);
    W8(object + 4, R8(object + 4) & ~CALLBACK_REGISTERED);
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < callback_count; ++i)
        if (callbacks[i].object == object) { callbacks[i] = callbacks[--callback_count]; break; }
    pthread_mutex_unlock(&lock);
}
static void register_result(CPU *c, uint32_t object, uint64_t call) {
    rt_span(c, object, 12);
    pthread_mutex_lock(&lock);
    if (grow((void **)&results, &result_capacity, result_count, sizeof(*results))) {
        pthread_mutex_unlock(&lock); rt_trap(c, c->eip, "Steam: out of memory");
    }
    results[result_count++] = (Pending){object, call};
    pthread_mutex_unlock(&lock);
}
static void unregister_result(uint32_t object, uint64_t call) {
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < result_count; ++i)
        if (results[i].object == object && results[i].call == call) { results[i] = results[--result_count]; break; }
    pthread_mutex_unlock(&lock);
}

// Callbacks whose guest i386 layout differs from the host ARM64 layout because
// uint64 members are 4-byte aligned on i386 and 8-byte aligned on ARM64.
// Tail-padding entries keep every field at the same offset and only differ in the
// final size, so the guest prefix of the host bytes is the whole guest struct.
// LobbyCreated_t is repacked field by field (EResult, then uint64 lobby).
static const struct { int32_t id, host, guest; } tail_padding[] = {
    {304, 16, 12},    // PersonaStateChange_t { uint64 m_ulSteamID; int m_nChangeFlags; }
    {504, 24, 20},    // LobbyEnter_t { uint64 lobby; uint32 permissions; bool locked; uint32 response; }
    {505, 24, 20},    // LobbyDataUpdate_t { uint64 lobby; uint64 member; uint8 success; }
    {506, 32, 28},    // LobbyChatUpdate_t { uint64, uint64, uint64, uint32 }
    {512, 24, 20},    // LobbyKicked_t { uint64, uint64, uint8 }
    {1203, 16, 12},   // P2PSessionConnectFail_t { CSteamID, uint8 }
    {2002, 16, 12},   // GameStatsSessionClosed_t { uint64 m_ulSessionID; EResult m_eResult; }
};
static bool steam_callback_translate(int32_t id, const void *host, int32_t host_size, void *guest, int32_t guest_size) {
    if (id == 513 && host_size == 16 && guest_size == 12) {   // LobbyCreated_t: EResult, 4 bytes padding, uint64 lobby
        memcpy(guest, host, 4);
        memcpy((uint8_t *)guest + 4, (const uint8_t *)host + 8, 8);
        return true;
    }
    for (size_t i = 0; i < sizeof(tail_padding) / sizeof(*tail_padding); ++i)
        if (tail_padding[i].id == id && tail_padding[i].host == host_size && tail_padding[i].guest == guest_size) {
            memcpy(guest, host, (size_t)guest_size);
            return true;
        }
    return false;
}

// Appelle Run sur l'objet invité après avoir vérifié GetCallbackSizeBytes.
static void deliver(CPU *c, uint32_t object, int32_t id, const void *data, int32_t size,
                    int result, int failed, uint64_t call) {
    uint32_t vtable = R32(object);
    int32_t expected = (int32_t)rt_invoke(c, R32(vtable + 8), &object, 1);
    uint8_t *translated = NULL;
    if (expected != size && expected > 0 && (translated = malloc((size_t)expected)) != NULL) {
        if (steam_callback_translate(id, data, size, translated, expected)) { data = translated; size = expected; }
        else { free(translated); translated = NULL; }
    }
    if (expected != size) {
        free(translated);
        snprintf(message, sizeof(message), "Steam: callback %d is %d bytes on the host but the guest object expects %d",
                 id, size, expected);
        rt_trap(c, c->eip, message);
    }
    uint32_t buffer = rt_alloc(size > 0 ? (uint32_t)size : 1);
    if (!buffer) { free(translated); rt_trap(c, c->eip, "Steam: callback buffer allocation failed"); }
    if (size > 0) memcpy(GPTR(buffer), data, (size_t)size);
    free(translated);
    if (result) {
        uint32_t args[] = {object, buffer, failed ? 1u : 0u, (uint32_t)call, (uint32_t)(call >> 32)};
        rt_invoke(c, R32(vtable + 4), args, 5);
    } else {
        uint32_t args[] = {object, buffer};
        rt_invoke(c, R32(vtable), args, 2);
    }
    rt_free(buffer);
}

static void dispatch_callback(CPU *c, int32_t id, const void *data, int32_t size, int server) {
    static int trace = -1; if (trace < 0) trace = getenv("P2_STEAM_TRACE") != NULL;
    if (trace) fprintf(stderr, "[steam] callback id=%d size=%d server=%d\n", id, size, server);
    if (trace && id == 143 && data && size >= 12) {
        const unsigned char *b = data; uint32_t response; memcpy(&response, b + 8, 4);
        fprintf(stderr, "[steam] ValidateAuthTicketResponse response=%u\n", response);
    }
    pthread_mutex_lock(&lock);
    size_t count = 0;
    uint32_t *targets = callback_count ? malloc(callback_count * sizeof(*targets)) : NULL;
    for (size_t i = 0; targets && i < callback_count; ++i)
        if (callbacks[i].id == id && !!(R8(callbacks[i].object + 4) & CALLBACK_GAMESERVER) == server)
            targets[count++] = callbacks[i].object;
    pthread_mutex_unlock(&lock);
    for (size_t t = 0; t < count; ++t) {
        pthread_mutex_lock(&lock);
        int alive = 0;   // un gestionnaire précédent a pu désinscrire celui-ci
        for (size_t i = 0; i < callback_count && !alive; ++i) alive = callbacks[i].object == targets[t] && callbacks[i].id == id;
        pthread_mutex_unlock(&lock);
        if (alive) deliver(c, targets[t], id, data, size, 0, 0, 0);
    }
    free(targets);
}

static void dispatch_result(CPU *c, uint64_t call, int32_t id, const void *data, int32_t size, int failed) {
    for (;;) {
        pthread_mutex_lock(&lock);
        uint32_t object = 0;
        for (size_t i = 0; i < result_count && !object; ++i)
            if (results[i].call == call) { object = results[i].object; results[i] = results[--result_count]; }
        pthread_mutex_unlock(&lock);
        if (!object) return;
        deliver(c, object, id, data, size, 1, failed, call);
    }
}

typedef struct { int32_t user, id; uint8_t *param; int32_t size; } CallbackMsg;
// Symboles de la distribution manuelle, résolus une fois (enable_manual_dispatch) :
// RunCallbacks est appelé à chaque image, et la dylib n'est jamais déchargée.
static struct {
    int32_t (*pipe[2])(void);                                  // [0] client, [1] serveur de jeu
    void (*run_frame)(int32_t);
    bool (*next)(int32_t, CallbackMsg *);
    void (*release)(int32_t);
    bool (*result)(int32_t, uint64_t, void *, int32_t, int32_t, bool *);
} dispatch;
static void run_callbacks(CPU *c, int server) {
    static int trace_ids = -1; if (trace_ids < 0) trace_ids = getenv("P2_STEAM_TRACE") != NULL;
    if (!manual_dispatch || dispatching[server]) return;   // pas de ré-entrance, comme la dylib
    int32_t pipe = dispatch.pipe[server]();
    if (!pipe) return;
    dispatching[server] = 1;
    dispatch.run_frame(pipe);
    bool (*next)(int32_t, CallbackMsg *) = dispatch.next;
    void (*release)(int32_t) = dispatch.release;
    bool (*result)(int32_t, uint64_t, void *, int32_t, int32_t, bool *) = dispatch.result;
    CallbackMsg msg;
    while (next(pipe, &msg)) {
        if (trace_ids) fprintf(stderr, "[steam] pump id=%d size=%d server=%d\n", msg.id, msg.size, server);
        if (msg.id == CALL_COMPLETED && msg.size >= 16) {
            uint64_t call; int32_t id; uint32_t size;
            memcpy(&call, msg.param, 8); memcpy(&id, msg.param + 8, 4); memcpy(&size, msg.param + 12, 4);
            void *buffer = malloc(size ? size : 1);
            bool failed = false;
            if (buffer && result(pipe, call, buffer, (int32_t)size, id, &failed))
                dispatch_result(c, call, id, buffer, (int32_t)size, failed);
            free(buffer);
        }
        dispatch_callback(c, msg.id, msg.param, msg.size, server);
        release(pipe);
    }
    dispatching[server] = 0;
}

// ---------------------------------------------------------------- confidentialité
// steamclient.dylib écrit le SteamID64 du compte sur stderr pendant l'initialisation.
// On capture stderr le temps de l'appel et on masque tout SteamID64 (7656119 + 10
// chiffres) avant de le réémettre, pour qu'il n'atteigne pas les journaux.
typedef struct { int saved, pipe; } Capture;
static void capture_begin(Capture *k) {
    int ends[2];
    k->saved = k->pipe = -1;
    fflush(stderr);
    if (pipe(ends)) return;
    fcntl(ends[0], F_SETFL, O_NONBLOCK); fcntl(ends[1], F_SETFL, O_NONBLOCK);   // jamais de blocage
    k->saved = dup(2);
    if (k->saved < 0 || dup2(ends[1], 2) < 0) {
        if (k->saved >= 0) close(k->saved);
        close(ends[0]); close(ends[1]); k->saved = -1; return;
    }
    close(ends[1]);
    k->pipe = ends[0];
}
void steam_mask_ids(char *text, size_t length) {
    for (size_t i = 0; i + 17 <= length; ++i) {
        if (memcmp(text + i, "7656119", 7) || (i && isdigit((unsigned char)text[i - 1]))) continue;
        size_t digits = 7;
        while (i + digits < length && isdigit((unsigned char)text[i + digits])) ++digits;
        if (digits == 17) memset(text + i, 'X', 17);
    }
}
static void capture_end(Capture *k) {
    if (k->saved < 0) return;
    fflush(stderr);
    dup2(k->saved, 2); close(k->saved);
    char buffer[65536];
    size_t used = 0;
    ssize_t n;
    while (used < sizeof(buffer) && (n = read(k->pipe, buffer + used, sizeof(buffer) - used)) > 0) used += (size_t)n;
    close(k->pipe);
    steam_mask_ids(buffer, used);
    fwrite(buffer, 1, used, stderr);
}

// ---------------------------------------------------------------- imports invités
static void enable_manual_dispatch(CPU *c) {
    if (manual_dispatch) return;
    FLAT(void (*)(void), "SteamAPI_ManualDispatch_Init")();
    dispatch.pipe[0] = FLAT(int32_t (*)(void), "SteamAPI_GetHSteamPipe");
    dispatch.pipe[1] = FLAT(int32_t (*)(void), "SteamGameServer_GetHSteamPipe");
    dispatch.run_frame = FLAT(void (*)(int32_t), "SteamAPI_ManualDispatch_RunFrame");
    dispatch.next = FLAT(bool (*)(int32_t, CallbackMsg *), "SteamAPI_ManualDispatch_GetNextCallback");
    dispatch.release = FLAT(void (*)(int32_t), "SteamAPI_ManualDispatch_FreeLastCallback");
    dispatch.result = FLAT(bool (*)(int32_t, uint64_t, void *, int32_t, int32_t, bool *), "SteamAPI_ManualDispatch_GetAPICallResult");
    manual_dispatch = 1;
    if (getenv("P2_STEAM_TRACE")) fprintf(stderr, "[steam] manual dispatch enabled\n");
}

static void log_once(int *done, const char *what) {
    if (!*done) { *done = 1; fprintf(stderr, "steam: %s ignored (breakpad stays disabled)\n", what); }
}

// Mécanisme documenté par Valve : SteamAppId désigne le jeu ; le client vérifie
// toujours la possession. Pris dans config/local.json s'il manque.
static void set_app_id(void) {
    char appid[32];
    // Le lanceur de Half-Life 2 laisse SteamAppId défini mais vide : traité comme absent.
    const char *current = getenv("SteamAppId");
    if ((!current || !*current) && config_value("steam_appid", appid, sizeof(appid))) {
        setenv("SteamAppId", appid, 1); setenv("SteamGameId", appid, 1);
        fprintf(stderr, "steam: SteamAppId=%s from config/local.json\n", appid);
    }
}

// Sans SteamAPI_Init réussi, SteamApps() reste nul et le moteur s'arrête au
// chargement de la DLL serveur (SV_InitGameDLL) par Error("Steam is not
// running. You must start Steam in order to play this game."), texte que
// Sys_Error du client Linux n'imprime nulle part (Sys_Printf : developer
// seulement). Le pont le dit donc lui-même, à chaque échec (cinq en tout au
// démarrage de Portal 2) : le dernier précède de peu la sortie, et la fin du
// journal est ce qu'on lit. steam_running : réponse de SteamAPI_IsSteamRunning,
// -1 si inconnue.
const char *steam_init_failure_note(int steam_running) {
    if (steam_running > 0)
        return "steam: SteamAPI_Init failed although the Steam client is running (logged out, offline, or the game "
               "is not in this account's library?); the engine stops at startup without Steam.\n";
    if (!steam_running)
        return "steam: the Steam client is not running; the engine stops at startup without it (\"Steam is not "
               "running\"). Start Steam, log in, then launch the game again.\n";
    return "steam: SteamAPI_Init failed (see the Steam lines above); the engine stops at startup without Steam. "
           "Check that Steam is running and logged in, then launch the game again.\n";
}
static void report_init_failure(void) {
    void *handle = open_library();
    bool (*running)(void) = handle ? (bool (*)(void))dlsym(handle, "SteamAPI_IsSteamRunning") : NULL;
    fputs(steam_init_failure_note(running ? running() : -1), stderr);
}

// SteamErrMsg du SDK 1.59+ : char[k_cchMaxSteamErrMsg = 1024], écrit par la dylib.
#define STEAM_ERR_MSG 1024u
// Liste des versions à vérifier : chaînes terminées par NUL, la dernière suivie d'un
// second NUL (SteamAPI_InitEx). Chaque chaîne est validée en mémoire invitée.
static const char *interface_list(CPU *c, uint32_t address) {
    if (!address) return NULL;
    uint32_t at = address;
    for (int n = 0; n < 256; ++n) {
        size_t length = rt_string_length(c, at);
        if (!length) return GPTR(address);
        at += (uint32_t)length + 1;
    }
    rt_trap(c, c->eip, "Steam: unterminated interface version list");
    return NULL;
}

static int steam_shim(CPU *c, const char *name) {
    static int breakpad_logged, comment_logged, minidump_logged, breakpad_app_logged;
    if (strstr(name, "::")) return method_shim(c, name);
    if (strncmp(name, "Steam", 5)) return 0;
    if (!strcmp(name, "SteamInternal_SteamAPI_Init")) {
        // ESteamAPIInitResult (const char *pszInternalCheckInterfaceVersions, SteamErrMsg *)
        set_app_id();
        const char *versions = interface_list(c, arg(c, 0));
        char *message = arg(c, 1) ? steam_out(c, arg(c, 1), STEAM_ERR_MSG) : NULL;
        int32_t (*init)(const char *, char *) = FLAT(int32_t (*)(const char *, char *), name);
        Capture capture; capture_begin(&capture);
        int32_t result = init(versions, message);
        capture_end(&capture);
        if (result) {
            fprintf(stderr, "steam: SteamAPI_InitEx failed (%d): %s (SteamAppId=%s, versions:", result,
                    message ? message : "", getenv("SteamAppId") ? getenv("SteamAppId") : "unset");
            for (const char *v = versions; v && *v; v += strlen(v) + 1) fprintf(stderr, " %s", v);
            fputs(")\n", stderr);
            report_init_failure();
        }
        else enable_manual_dispatch(c);
        c->eax = (uint32_t)result;
    } else if (!strcmp(name, "SteamInternal_GameServer_Init_V2")) {
        // (uint32 unIP, uint16 usGamePort, uint16 usQueryPort, EServerMode, const char *pchVersionString,
        //  const char *pszInternalCheckInterfaceVersions, SteamErrMsg *) -> ESteamAPIInitResult
        const char *version = steam_in_string(c, arg(c, 4));
        const char *versions = interface_list(c, arg(c, 5));
        char *message = arg(c, 6) ? steam_out(c, arg(c, 6), STEAM_ERR_MSG) : NULL;
        int32_t (*init)(uint32_t, uint16_t, uint16_t, int32_t, const char *, const char *, char *) =
            FLAT(int32_t (*)(uint32_t, uint16_t, uint16_t, int32_t, const char *, const char *, char *), name);
        Capture capture; capture_begin(&capture);
        int32_t result = init(arg(c, 0), (uint16_t)arg(c, 1), (uint16_t)arg(c, 2), (int32_t)arg(c, 3), version, versions, message);
        capture_end(&capture);
        if (result) fprintf(stderr, "steam: SteamGameServer_InitEx failed (%d): %s\n", result, message ? message : "");
        else enable_manual_dispatch(c);
        c->eax = (uint32_t)result;
    } else if (!strcmp(name, "SteamAPI_SetBreakpadAppID")) {
        log_once(&breakpad_app_logged, "SteamAPI_SetBreakpadAppID");
    } else if (!strcmp(name, "SteamAPI_InitSafe")) {
        set_app_id();
        bool (*init)(void) = FLAT(bool (*)(void), "SteamAPI_InitSafe");
        Capture capture; capture_begin(&capture);
        bool ok = init();
        capture_end(&capture);
        if (ok) enable_manual_dispatch(c);
        else report_init_failure();
        c->eax = ok;
    } else if (!strcmp(name, "SteamAPI_Shutdown")) {
        FLAT(void (*)(void), "SteamAPI_Shutdown")();
    } else if (!strcmp(name, "SteamAPI_RestartAppIfNecessary")) {
        c->eax = FLAT(bool (*)(uint32_t), "SteamAPI_RestartAppIfNecessary")(arg(c, 0));
    } else if (!strcmp(name, "SteamAPI_RunCallbacks")) {
        static int rc_seen = 0;
        if (getenv("P2_STEAM_TRACE") && rc_seen < 3) { fprintf(stderr, "[steam] RunCallbacks manual=%d\n", manual_dispatch); ++rc_seen; }
        steam_deliver_warnings(c);
        run_callbacks(c, 0);
    } else if (!strcmp(name, "SteamGameServer_RunCallbacks")) {
        steam_deliver_warnings(c);
        run_callbacks(c, 1);
    } else if (!strcmp(name, "SteamAPI_RegisterCallback")) {
        register_callback(c, arg(c, 0), (int32_t)arg(c, 1));
    } else if (!strcmp(name, "SteamAPI_UnregisterCallback")) {
        unregister_callback(c, arg(c, 0));
    } else if (!strcmp(name, "SteamAPI_RegisterCallResult")) {
        register_result(c, arg(c, 0), R64(c->esp + 8));
    } else if (!strcmp(name, "SteamAPI_UnregisterCallResult")) {
        unregister_result(arg(c, 0), R64(c->esp + 8));
    } else if (!strcmp(name, "SteamAPI_GetHSteamPipe")) {
        c->eax = (uint32_t)FLAT(int32_t (*)(void), "SteamAPI_GetHSteamPipe")();
    } else if (!strcmp(name, "SteamAPI_GetHSteamUser")) {
        c->eax = (uint32_t)FLAT(int32_t (*)(void), "SteamAPI_GetHSteamUser")();
    } else if (!strcmp(name, "SteamGameServer_GetHSteamPipe")) {
        c->eax = (uint32_t)FLAT(int32_t (*)(void), "SteamGameServer_GetHSteamPipe")();
    } else if (!strcmp(name, "SteamGameServer_GetHSteamUser")) {
        c->eax = (uint32_t)FLAT(int32_t (*)(void), "SteamGameServer_GetHSteamUser")();
    } else if (!strcmp(name, "SteamGameServer_GetIPCCallCount")) {
        c->eax = FLAT(uint32_t (*)(void), "SteamGameServer_GetIPCCallCount")();
    } else if (!strcmp(name, "SteamGameServer_Shutdown")) {
        FLAT(void (*)(void), "SteamGameServer_Shutdown")();
    } else if (!strcmp(name, "SteamAPI_SetTryCatchCallbacks")) {
        FLAT(void (*)(bool), "SteamAPI_SetTryCatchCallbacks")(R8(c->esp + 4) != 0);
    } else if (!strcmp(name, "SteamAPI_ReleaseCurrentThreadMemory")) {
        FLAT(void (*)(void), "SteamAPI_ReleaseCurrentThreadMemory")();
    } else if (!strcmp(name, "SteamAPI_Init")) {
        // L4D2's engine calls the old flat SteamAPI_Init: forward it and enable the
        // manual callback pump like SteamAPI_InitSafe does (without it RunCallbacks
        // never delivers anything: no LobbyCreated_t, no GameLobbyJoinRequested_t).
        set_app_id();
        bool ok = FLAT(bool (*)(void), "SteamAPI_Init")();
        if (ok) enable_manual_dispatch(c);
        c->eax = ok;
    } else if (!strcmp(name, "SteamAPI_IsSteamRunning")) {
        c->eax = FLAT(bool (*)(void), "SteamAPI_IsSteamRunning")();
    } else if (!strcmp(name, "SteamAPI_GetSteamInstallPath")) {
        c->eax = steam_guest_string(c, FLAT(const char *(*)(void), "SteamAPI_GetSteamInstallPath")());
    } else if (!strcmp(name, "SteamAPI_UseBreakpadCrashHandler")) {
        log_once(&breakpad_logged, "SteamAPI_UseBreakpadCrashHandler");
    } else if (!strcmp(name, "SteamAPI_SetMiniDumpComment")) {
        log_once(&comment_logged, "SteamAPI_SetMiniDumpComment");
    } else if (!strcmp(name, "SteamAPI_WriteMiniDump")) {
        log_once(&minidump_logged, "SteamAPI_WriteMiniDump");
    } else if (!strcmp(name, "SteamInternal_ContextInit")) {
        c->eax = context_init(c, arg(c, 0));
    } else if (!strcmp(name, "SteamInternal_CreateInterface")) {
        const char *version = steam_in_string(c, arg(c, 0));
        void *host = FLAT(void *(*)(const char *), "SteamInternal_CreateInterface")(version);
        c->eax = steam_proxy(c, host, version);
    } else if (!strcmp(name, "SteamInternal_FindOrCreateUserInterface") ||
               !strcmp(name, "SteamInternal_FindOrCreateGameServerInterface")) {
        const char *version = steam_in_string(c, arg(c, 1));
        void *host = FLAT(void *(*)(int32_t, const char *), name)((int32_t)arg(c, 0), version);
        c->eax = steam_proxy(c, host, version);
    } else if (!strcmp(name, "SteamInternal_GameServer_Init")) {
        // (uint32 unIP, uint16 usLegacySteamPort, uint16 usGamePort, uint16 usQueryPort,
        //  EServerMode eServerMode, const char *pchVersionString) ; six arguments dans la dylib.
        // Les SDK 1.60+ (seuls disponibles sur Linux arm64) ne l'exportent plus : même appel
        // par _V2, sans le port Steam hérité, sans liste de versions à vérifier, 0 = succès.
        void *handle = open_library();
        bool (*init)(uint32_t, uint16_t, uint16_t, uint16_t, int32_t, const char *) =
            handle ? (bool (*)(uint32_t, uint16_t, uint16_t, uint16_t, int32_t, const char *))dlsym(handle, name) : NULL;
        int32_t (*init_v2)(uint32_t, uint16_t, uint16_t, int32_t, const char *, const char *, char *) = init ? NULL :
            FLAT(int32_t (*)(uint32_t, uint16_t, uint16_t, int32_t, const char *, const char *, char *),
                 "SteamInternal_GameServer_Init_V2");
        const char *version = steam_in_string(c, arg(c, 5));
        char message[STEAM_ERR_MSG] = "";
        Capture capture; capture_begin(&capture);
        bool ok = init ? init(arg(c, 0), (uint16_t)arg(c, 1), (uint16_t)arg(c, 2), (uint16_t)arg(c, 3), (int32_t)arg(c, 4), version)
                       : init_v2(arg(c, 0), (uint16_t)arg(c, 2), (uint16_t)arg(c, 3), (int32_t)arg(c, 4), version, "\0", message) == 0;
        capture_end(&capture);
        if (!ok && message[0]) fprintf(stderr, "steam: SteamGameServer_InitEx failed: %s\n", message);
        if (ok) enable_manual_dispatch(c);
        c->eax = ok;
    } else return 0;
    return 1;
}
RT_SHIM_PROVIDER(steam_shim)

// ---- SetWarningMessageHook : rappel invité void (*)(int severity, const char *text) ----
// Steam appelle le crochet de façon synchrone pendant un appel de l'API (thread
// invité dans un shim, porte tenue : rt_shim_cpu) ou depuis un de ses threads.
// Dans ce second cas, pas de rt_guest_enter (un thread invité peut tenir la
// porte dans un appel Steam qui attend un verrou de ce thread) : le texte est
// recopié dans une file hôte, livrée par le prochain SteamAPI_RunCallbacks.
// SteamID64 masqués dans les deux cas.
static uint32_t warning_hook;
static void call_warning_hook(CPU *c, uint32_t fn, int severity, const char *text) {
    size_t length = strlen(text);
    uint32_t guest = rt_alloc((uint32_t)length + 1);
    if (!guest) rt_trap(c, c->eip, "Steam warning hook: guest memory exhausted");
    memcpy(GPTR(guest), text, length + 1);
    steam_mask_ids((char *)GPTR(guest), length);
    uint32_t arguments[] = {(uint32_t)severity, guest};
    rt_invoke(c, fn, arguments, 2);
    rt_free(guest);
}
#define WARNING_QUEUE 32
static struct { uint32_t fn; int severity; char *text; } warning_queue[WARNING_QUEUE];
static unsigned warning_count;   // écrit sous warning_lock, lu sans verrou pour le cas vide
static pthread_mutex_t warning_lock = PTHREAD_MUTEX_INITIALIZER;
static void host_warning_hook(int severity, const char *text) {
    uint32_t fn = __atomic_load_n(&warning_hook, __ATOMIC_ACQUIRE);
    if (!fn || !text) return;
    CPU *c = rt_shim_cpu();
    if (c) { call_warning_hook(c, fn, severity, text); return; }
    char *copy = strdup(text);
    if (copy) steam_mask_ids(copy, strlen(copy));
    pthread_mutex_lock(&warning_lock);
    int queued = copy && warning_count < WARNING_QUEUE;
    if (queued) {
        warning_queue[warning_count].fn = fn; warning_queue[warning_count].severity = severity;
        warning_queue[warning_count].text = copy;
        __atomic_store_n(&warning_count, warning_count + 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&warning_lock);
    if (!queued) { fprintf(stderr, "steam: warning not delivered (queue full): %s\n", copy ? copy : "?"); free(copy); }
}
// Thread invité, porte tenue (SteamAPI_RunCallbacks).
void steam_deliver_warnings(CPU *c) {
    if (!__atomic_load_n(&warning_count, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&warning_lock);
    unsigned count = warning_count;
    __typeof__(warning_queue[0]) pending[WARNING_QUEUE];
    memcpy(pending, warning_queue, count * sizeof(*pending));
    __atomic_store_n(&warning_count, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&warning_lock);
    for (unsigned i = 0; i < count; ++i) {
        call_warning_hook(c, pending[i].fn, pending[i].severity, pending[i].text);
        free(pending[i].text);
    }
}
static void set_warning_hook(CPU *c, void *self, uint32_t args, const char *symbol) {
    typedef void (*Hook)(int, const char *);
    typedef void (*F)(void *, Hook);
    uint32_t fn = R32(args);
    __atomic_store_n(&warning_hook, fn, __ATOMIC_RELEASE);
    ((F)steam_flat(c, symbol))(self, fn ? host_warning_hook : NULL);
}
void steam_manual_client_warning_hook(CPU *c, void *self, uint32_t args, uint32_t sret) {
    (void)sret; set_warning_hook(c, self, args, "SteamAPI_ISteamClient_SetWarningMessageHook");
}
void steam_manual_utils_warning_hook(CPU *c, void *self, uint32_t args, uint32_t sret) {
    (void)sret; set_warning_hook(c, self, args, "SteamAPI_ISteamUtils_SetWarningMessageHook");
}

// Tests : déclenche le crochet hôte comme le ferait Steam.
void steam_test_warning_hook(uint32_t guest_fn, int severity, const char *text) {
    __atomic_store_n(&warning_hook, guest_fn, __ATOMIC_RELEASE);
    host_warning_hook(severity, text);
    __atomic_store_n(&warning_hook, 0, __ATOMIC_RELEASE);
}
