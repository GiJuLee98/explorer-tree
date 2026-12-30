/* 트리 전용 파일 탐색기 (순수 C + Win32) */
#define UNICODE
#define _UNICODE
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <uxtheme.h>
#include <dwmapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uxtheme.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

#define APP_TITLE   L"Explorer"
#define ID_OPEN     100
#define ID_REFRESH  101
#define ID_REVEAL   102
#define ID_COPY     103
#define ID_COPY_REL 104
#define ID_TOPMOST  105
#define ID_COLLAPSE 106
#define ID_UP       107
#define ID_ADDRESS  108
#define ID_BACK     109
#define ID_FORWARD  110

#define WM_NAVIGATE (WM_APP + 1)   /* lParam: free해야 하는 경로 */
#define BAR_HEIGHT  32             /* 96 DPI 기준 */
#define COLOR_FIELD RGB(60, 60, 60)

/* VS Code 다크 테마와 비슷한 색 */
#define COLOR_BACK  RGB(37, 37, 38)
#define COLOR_TEXT  RGB(204, 204, 204)

typedef struct {
    BOOL isDir;
    BOOL loaded;
    BOOL descending;   /* 바로 아래 항목의 이름순이 Z-A */
    wchar_t path[1];   /* 실제 길이만큼 할당 */
} Node;

typedef struct {
    wchar_t *name;
    DWORD attr;
} Entry;

typedef struct {
    wchar_t **items;
    int count, cap;
} PathList;

static HWND g_main, g_tree;
static HFONT g_font;
static HWND g_up, g_address;      /* 위 줄의 버튼과 주소창 */
static HWND g_backButton, g_forwardButton;
static PathList g_back, g_forward;   /* 방문 기록. 마지막 항목이 가장 최근 */
static wchar_t *g_clickedDir;     /* 마지막으로 클릭한 폴더 (더블클릭용) */
static wchar_t *g_root;
static PathList g_descFolders;   /* Z-A로 정하는 폴더들 */
static BOOL g_topmost;           /* 항상 위 */
static BOOL g_sortDesc;          /* compare_entries가 쓰는 현재 방향 */
static int g_dpi = 96;

/* 변경 감시 */
static HANDLE g_watch = INVALID_HANDLE_VALUE;
static OVERLAPPED g_overlapped;
static DWORD g_changes[16 * 1024];   /* 64KB, DWORD 정렬 필요 */
static PathList g_dirty;             /* 다시 읽을 폴더 */
static BOOL g_dirtyAll, g_pending, g_menuOpen;

#define TIMER_SYNC  1

/* ---------- 문자열/경로 ---------- */

static wchar_t *join_path(const wchar_t *dir, const wchar_t *name)
{
    size_t dl = wcslen(dir), nl = wcslen(name);
    wchar_t *p = malloc((dl + nl + 2) * sizeof *p);
    if (!p) return NULL;
    wmemcpy(p, dir, dl);
    if (dl && dir[dl - 1] != L'\\') p[dl++] = L'\\';
    wmemcpy(p + dl, name, nl + 1);
    return p;
}

/* MAX_PATH(260자)보다 긴 경로도 열거할 수 있게 \\?\ 를 붙인다 */
static wchar_t *search_pattern(const wchar_t *dir)
{
    const wchar_t *prefix = L"\\\\?\\";
    wchar_t *p, *joined;
    size_t len;

    if (!wcsncmp(dir, L"\\\\?\\", 4)) prefix = L"";
    else if (!wcsncmp(dir, L"\\\\", 2)) { prefix = L"\\\\?\\UNC\\"; dir += 2; }

    joined = join_path(dir, L"*");
    if (!joined) return NULL;
    len = wcslen(prefix) + wcslen(joined) + 1;
    p = malloc(len * sizeof *p);
    if (p) { wcscpy_s(p, len, prefix); wcscat_s(p, len, joined); }
    free(joined);
    return p;
}

static void list_add(PathList *l, const wchar_t *s)
{
    if (l->count == l->cap) {
        int cap = l->cap ? l->cap * 2 : 16;
        wchar_t **n = realloc(l->items, cap * sizeof *n);
        if (!n) return;
        l->items = n;
        l->cap = cap;
    }
    l->items[l->count] = _wcsdup(s);
    if (l->items[l->count]) l->count++;
}

static BOOL list_has(const PathList *l, const wchar_t *s)
{
    int i;
    for (i = 0; i < l->count; i++)
        if (!_wcsicmp(l->items[i], s)) return TRUE;
    return FALSE;
}

static void list_free(PathList *l)
{
    int i;
    for (i = 0; i < l->count; i++) free(l->items[i]);
    free(l->items);
}

/* ---------- 트리 ---------- */

static Node *node_of(HTREEITEM item)
{
    TVITEMW tv = {0};
    if (!item) return NULL;
    tv.mask = TVIF_PARAM;
    tv.hItem = item;
    return TreeView_GetItem(g_tree, &tv) ? (Node *)tv.lParam : NULL;
}

/* 확장자 기준 아이콘만 조회해서 디스크 접근을 피한다 */
static int icon_index(const wchar_t *name, DWORD attr, UINT extra)
{
    SHFILEINFOW sfi = {0};
    SHGetFileInfoW(name, attr, &sfi, sizeof sfi,
                   SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES | extra);
    return sfi.iIcon;
}

static HTREEITEM add_item(HTREEITEM parent, HTREEITEM after, const wchar_t *label,
                          const wchar_t *path, BOOL isDir)
{
    TVINSERTSTRUCTW is = {0};
    DWORD attr = isDir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    size_t len = wcslen(path);
    Node *n = malloc(sizeof *n + len * sizeof(wchar_t));
    HTREEITEM h;

    if (!n) return NULL;
    n->isDir = isDir;
    n->loaded = FALSE;
    n->descending = isDir && list_has(&g_descFolders, path);
    wmemcpy(n->path, path, len + 1);

    is.hParent = parent;
    is.hInsertAfter = after;
    is.itemex.mask = TVIF_TEXT | TVIF_PARAM | TVIF_IMAGE | TVIF_SELECTEDIMAGE | TVIF_CHILDREN;
    is.itemex.pszText = (wchar_t *)label;
    is.itemex.lParam = (LPARAM)n;
    is.itemex.iImage = is.itemex.iSelectedImage = icon_index(label, attr, 0);
    is.itemex.cChildren = isDir;
    if (isDir) {
        is.itemex.mask |= TVIF_EXPANDEDIMAGE;
        is.itemex.iExpandedImage = icon_index(label, attr, SHGFI_OPENICON);
    }
    h = TreeView_InsertItem(g_tree, &is);
    if (!h) free(n);
    return h;
}

/* 폴더 먼저, 그다음 Windows 탐색기와 같은 이름순 */
static int compare_entries(const void *a, const void *b)
{
    const Entry *x = a, *y = b;
    int xd = (x->attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
    int yd = (y->attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (xd != yd) return yd - xd;
    xd = StrCmpLogicalW(x->name, y->name);
    if (!xd) xd = wcscmp(x->name, y->name);
    return g_sortDesc ? -xd : xd;
}

/* 폴더 한 단계를 읽어 정렬한다. 결과는 free_entries로 해제 */
static Entry *read_entries(const wchar_t *dir, BOOL descending, int *outCount)
{
    WIN32_FIND_DATAW fd;
    Entry *entries = NULL;
    int count = 0, cap = 0;
    wchar_t *pattern = search_pattern(dir);
    HANDLE find;

    *outCount = 0;
    if (!pattern) return NULL;
    find = FindFirstFileExW(pattern, FindExInfoBasic, &fd, FindExSearchNameMatch,
                            NULL, FIND_FIRST_EX_LARGE_FETCH);
    free(pattern);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            DWORD protectedOs = FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM;
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            if ((fd.dwFileAttributes & protectedOs) == protectedOs) continue;
            if (count == cap) {
                int ncap = cap ? cap * 2 : 64;
                Entry *n = realloc(entries, ncap * sizeof *n);
                if (!n) break;
                entries = n;
                cap = ncap;
            }
            entries[count].name = _wcsdup(fd.cFileName);
            entries[count].attr = fd.dwFileAttributes;
            if (entries[count].name) count++;
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }

    g_sortDesc = descending;
    if (count) qsort(entries, count, sizeof *entries, compare_entries);
    *outCount = count;
    return entries;
}

static void free_entries(Entry *entries, int count)
{
    int i;
    for (i = 0; i < count; i++) free(entries[i].name);
    free(entries);
}

static HTREEITEM add_entry(HTREEITEM parent, HTREEITEM after,
                           const wchar_t *dir, const Entry *e)
{
    wchar_t *path = join_path(dir, e->name);
    HTREEITEM h = NULL;
    if (path) {
        h = add_item(parent, after, e->name, path,
                     (e->attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
        free(path);
    }
    return h;
}

/* 펼침 화살표 표시 여부 */
static void set_has_children(HTREEITEM item, BOOL has)
{
    TVITEMW tv = {0};
    tv.mask = TVIF_CHILDREN;
    tv.hItem = item;
    tv.cChildren = has;
    TreeView_SetItem(g_tree, &tv);
}

/* 펼칠 때 한 단계만 읽는다 */
static void load_children(HTREEITEM item)
{
    Node *node = node_of(item);
    Entry *entries;
    int count, i;
    HCURSOR old;

    if (!node || !node->isDir || node->loaded) return;
    node->loaded = TRUE;

    old = SetCursor(LoadCursorW(NULL, IDC_WAIT));
    entries = read_entries(node->path, node->descending, &count);

    SendMessageW(g_tree, WM_SETREDRAW, FALSE, 0);
    for (i = 0; i < count; i++)
        add_entry(item, TVI_LAST, node->path, &entries[i]);
    free_entries(entries, count);
    SendMessageW(g_tree, WM_SETREDRAW, TRUE, 0);

    /* 비었거나 접근할 수 없는 폴더는 펼침 표시를 없앤다 */
    if (!count) set_has_children(item, FALSE);
    SetCursor(old);
}

/* ---------- 변경 반영: 바뀐 폴더만 기존 트리와 맞춘다 ---------- */

static void sync_folder(HTREEITEM item)
{
    Node *node = node_of(item);
    Entry *entries, key;
    HTREEITEM child, next, prev = TVI_FIRST;
    int count, i;

    if (!node || !node->isDir || !node->loaded) return;
    entries = read_entries(node->path, node->descending, &count);

    /* 1) 사라진 항목을 지운다 */
    for (child = TreeView_GetChild(g_tree, item); child; child = next) {
        Node *c = node_of(child);
        next = TreeView_GetNextSibling(g_tree, child);
        if (!c) continue;
        key.name = PathFindFileNameW(c->path);
        key.attr = c->isDir ? FILE_ATTRIBUTE_DIRECTORY : 0;
        if (!count || !bsearch(&key, entries, count, sizeof *entries, compare_entries))
            TreeView_DeleteItem(g_tree, child);
    }

    /* 2) 새 항목을 정렬 위치에 넣는다. 남은 항목은 같은 순서로 정렬되어 있다 */
    child = TreeView_GetChild(g_tree, item);
    for (i = 0; i < count; i++) {
        Node *c = node_of(child);
        if (c && !wcscmp(PathFindFileNameW(c->path), entries[i].name)) {
            prev = child;
            child = TreeView_GetNextSibling(g_tree, child);
        } else {
            HTREEITEM added = add_entry(item, prev, node->path, &entries[i]);
            if (added) prev = added;
        }
    }
    free_entries(entries, count);

    set_has_children(item, count > 0);
    if (!count) TreeView_SetItemState(g_tree, item, 0, TVIS_EXPANDED);
}

/* 읽어 둔 모든 폴더 (알림이 넘쳐 무엇이 바뀌었는지 모를 때) */
static void sync_all(HTREEITEM item)
{
    HTREEITEM child;
    sync_folder(item);
    for (child = TreeView_GetChild(g_tree, item); child;
         child = TreeView_GetNextSibling(g_tree, child))
        sync_all(child);
}

/* 열린 폴더 기준 상대 경로(길이 len)에 해당하는 트리 항목 */
static HTREEITEM find_item(const wchar_t *rel, size_t len)
{
    HTREEITEM item = TreeView_GetRoot(g_tree);
    const wchar_t *end = rel + len;

    while (item && rel < end) {
        const wchar_t *sep = rel;
        HTREEITEM child;
        while (sep < end && *sep != L'\\') sep++;
        for (child = TreeView_GetChild(g_tree, item); child;
             child = TreeView_GetNextSibling(g_tree, child)) {
            Node *c = node_of(child);
            const wchar_t *name = c ? PathFindFileNameW(c->path) : L"";
            if (wcslen(name) == (size_t)(sep - rel) && !_wcsnicmp(name, rel, sep - rel))
                break;
        }
        item = child;
        rel = sep < end ? sep + 1 : end;
    }
    return item;
}

static void apply_changes(void)
{
    HTREEITEM root = TreeView_GetRoot(g_tree);
    int i;

    SendMessageW(g_tree, WM_SETREDRAW, FALSE, 0);
    if (g_dirtyAll) {
        sync_all(root);
    } else {
        for (i = 0; i < g_dirty.count; i++) {
            const wchar_t *rel = g_dirty.items[i];
            sync_folder(find_item(rel, wcslen(rel)));
        }
    }
    SendMessageW(g_tree, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(g_tree, NULL, TRUE);

    list_free(&g_dirty);
    ZeroMemory(&g_dirty, sizeof g_dirty);
    g_dirtyAll = FALSE;
}

/* ---------- 변경 감시 ---------- */

static void stop_watch(void)
{
    DWORD bytes;
    if (g_watch == INVALID_HANDLE_VALUE) return;
    CancelIo(g_watch);
    GetOverlappedResult(g_watch, &g_overlapped, &bytes, TRUE);
    CloseHandle(g_watch);
    g_watch = INVALID_HANDLE_VALUE;
    ResetEvent(g_overlapped.hEvent);
}

/* 다음 알림을 요청한다. 하위 폴더까지, 이름이 바뀌는 변화만 */
static void read_changes(void)
{
    if (!ReadDirectoryChangesW(g_watch, g_changes, sizeof g_changes, TRUE,
                               FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME,
                               NULL, &g_overlapped, NULL)) {
        CloseHandle(g_watch);
        g_watch = INVALID_HANDLE_VALUE;
        ResetEvent(g_overlapped.hEvent);
    }
}

/* 감시할 수 없는 위치라면 F5로만 갱신된다 */
static void start_watch(void)
{
    stop_watch();
    list_free(&g_dirty);
    ZeroMemory(&g_dirty, sizeof g_dirty);
    g_dirtyAll = FALSE;
    g_watch = CreateFileW(g_root, FILE_LIST_DIRECTORY,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                          NULL, OPEN_EXISTING,
                          FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, NULL);
    if (g_watch != INVALID_HANDLE_VALUE) read_changes();
}

/* 알림이 오면 바뀐 폴더를 기록하고, 잠시 모았다가 한 번에 반영한다 */
static void on_change(void)
{
    DWORD bytes = 0;

    if (!GetOverlappedResult(g_watch, &g_overlapped, &bytes, FALSE)) {
        g_dirtyAll = TRUE;   /* 열린 폴더가 삭제된 경우 등 */
        stop_watch();
    } else {
        if (!bytes) {
            g_dirtyAll = TRUE;
        } else {
            const BYTE *p = (const BYTE *)g_changes;
            for (;;) {
                const FILE_NOTIFY_INFORMATION *info = (const FILE_NOTIFY_INFORMATION *)p;
                size_t len = info->FileNameLength / sizeof(wchar_t);
                wchar_t *parent;

                while (len && info->FileName[len - 1] != L'\\') len--;
                if (len) len--;   /* 구분자 제외. 0이면 열린 폴더 자체 */
                parent = malloc((len + 1) * sizeof *parent);
                if (parent) {
                    wmemcpy(parent, info->FileName, len);
                    parent[len] = L'\0';
                    if (!list_has(&g_dirty, parent)) list_add(&g_dirty, parent);
                    free(parent);
                }
                if (!info->NextEntryOffset) break;
                p += info->NextEntryOffset;
            }
        }
        ResetEvent(g_overlapped.hEvent);
        read_changes();
    }
    if (!g_pending) g_pending = SetTimer(g_main, TIMER_SYNC, 200, NULL) != 0;
}

static HTREEITEM build_root(void)
{
    const wchar_t *label = PathFindFileNameW(g_root);
    HTREEITEM root;

    TreeView_DeleteAllItems(g_tree);
    root = add_item(TVI_ROOT, TVI_LAST, *label ? label : g_root, g_root, TRUE);
    if (root) {
        load_children(root);
        TreeView_Expand(g_tree, root, TVE_EXPAND);
    }
    return root;
}

/* ---------- 마지막 폴더: exe 옆의 last-folder.txt (UTF-8) ---------- */

static BOOL state_file(wchar_t *out, DWORD cap, const wchar_t *name)
{
    DWORD len = GetModuleFileNameW(NULL, out, cap);
    if (!len || len >= cap || !PathRemoveFileSpecW(out)) return FALSE;
    return PathAppendW(out, name);
}

/* exe 위치에 쓸 수 없으면 조용히 넘어간다 */
static void save_last_folder(const wchar_t *folder)
{
    wchar_t file[MAX_PATH];
    char *utf8;
    int len;
    HANDLE h;
    DWORD written;

    if (!state_file(file, MAX_PATH, L"last-folder.txt")) return;
    len = WideCharToMultiByte(CP_UTF8, 0, folder, -1, NULL, 0, NULL, NULL);
    if (len <= 1 || !(utf8 = malloc(len))) return;
    WideCharToMultiByte(CP_UTF8, 0, folder, -1, utf8, len, NULL, NULL);

    h = CreateFileW(file, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        WriteFile(h, utf8, len - 1, &written, NULL);
        CloseHandle(h);
    }
    free(utf8);
}

/* 저장된 폴더가 아직 있으면 반환한다. 호출자가 free 한다 */
static wchar_t *load_last_folder(void)
{
    wchar_t file[MAX_PATH], *folder;
    char utf8[4096];
    DWORD got = 0, attr;
    HANDLE h;
    int len;

    if (!state_file(file, MAX_PATH, L"last-folder.txt")) return NULL;
    h = CreateFileW(file, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    if (!ReadFile(h, utf8, sizeof utf8, &got, NULL)) got = 0;
    CloseHandle(h);
    while (got && (utf8[got - 1] == '\r' || utf8[got - 1] == '\n')) got--;

    len = got ? MultiByteToWideChar(CP_UTF8, 0, utf8, got, NULL, 0) : 0;
    if (!len || !(folder = malloc((len + 1) * sizeof *folder))) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, utf8, got, folder, len);
    folder[len] = L'\0';

    attr = GetFileAttributesW(folder);
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        free(folder);
        return NULL;
    }
    return folder;
}

static BOOL set_root(const wchar_t *path)
{
    wchar_t *full, title[512];
    DWORD len = GetFullPathNameW(path, 0, NULL, NULL), attr;

    if (!len) return FALSE;
    full = malloc(len * sizeof *full);
    if (!full) return FALSE;
    GetFullPathNameW(path, len, full, NULL);
    PathRemoveBackslashW(full);   /* 드라이브 루트의 \는 남는다 */

    attr = GetFileAttributesW(full);
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        MessageBoxW(g_main, L"Cannot open the folder.", APP_TITLE, MB_ICONWARNING);
        free(full);
        return FALSE;
    }
    free(g_root);
    g_root = full;
    save_last_folder(g_root);
    start_watch();
    _snwprintf_s(title, _countof(title), _TRUNCATE, L"%s - %s", g_root, APP_TITLE);
    SetWindowTextW(g_main, title);
    TreeView_Select(g_tree, build_root(), TVGN_CARET);
    SetWindowTextW(g_address, g_root);
    EnableWindow(g_up, !PathIsRootW(g_root));
    InvalidateRect(g_up, NULL, TRUE);
    return TRUE;
}

/* ---------- 폴더 이동 ---------- */

/* 알림 처리 중에 트리를 지우지 않도록 메시지로 미룬다 */
static void request_navigate(const wchar_t *path)
{
    wchar_t *copy = _wcsdup(path);
    if (copy && !PostMessageW(g_main, WM_NAVIGATE, 0, (LPARAM)copy)) free(copy);
}

static void update_buttons(void)
{
    EnableWindow(g_backButton, g_back.count > 0);
    EnableWindow(g_forwardButton, g_forward.count > 0);
    InvalidateRect(g_backButton, NULL, TRUE);
    InvalidateRect(g_forwardButton, NULL, TRUE);
}

static void list_pop(PathList *l)
{
    if (l->count) free(l->items[--l->count]);
}

/* 새 폴더로 이동하고 이전 폴더를 기록한다. 앞으로 가기 기록은 사라진다 */
static BOOL navigate_to(const wchar_t *path)
{
    wchar_t *old = g_root ? _wcsdup(g_root) : NULL;
    BOOL ok = set_root(path);

    if (ok && old && _wcsicmp(old, g_root)) {
        list_add(&g_back, old);
        while (g_forward.count) list_pop(&g_forward);
        update_buttons();
    }
    free(old);
    return ok;
}

/* 지금 최상위 바로 아래에 path가 있으면 선택한다 (방금 있던 폴더 표시) */
static void select_child(const wchar_t *path)
{
    HTREEITEM item;

    for (item = TreeView_GetChild(g_tree, TreeView_GetRoot(g_tree)); item;
         item = TreeView_GetNextSibling(g_tree, item)) {
        Node *n = node_of(item);
        if (n && !_wcsicmp(n->path, path)) {
            TreeView_Select(g_tree, item, TVGN_CARET);
            TreeView_EnsureVisible(g_tree, item);
            return;
        }
    }
}

/* 뒤로: from=g_back, to=g_forward. 앞으로는 반대 */
static void go_history(PathList *from, PathList *to)
{
    wchar_t *old, *target;

    if (!from->count || !g_root) return;
    old = _wcsdup(g_root);
    target = _wcsdup(from->items[from->count - 1]);
    list_pop(from);   /* 없어진 폴더라면 기록에서 빠진다 */
    if (old && target && set_root(target)) {
        list_add(to, old);
        select_child(old);
    }
    update_buttons();
    free(old);
    free(target);
    SetFocus(g_tree);
}

/* 상위 폴더로 가고, 방금 있던 폴더를 선택해 둔다 */
static void go_up(void)
{
    wchar_t *parent, *old;

    if (!g_root || PathIsRootW(g_root)) return;
    parent = _wcsdup(g_root);
    old = _wcsdup(g_root);
    if (parent && old && PathRemoveFileSpecW(parent) && navigate_to(parent))
        select_child(old);
    free(parent);
    free(old);
    SetFocus(g_tree);
}

/* 주소창에 친 경로로 이동. 따옴표, %변수%, 현재 폴더 기준 상대 경로를 받는다 */
static void go_to_address(void)
{
    wchar_t typed[2048], expanded[2048], *p, *joined = NULL;
    size_t len;
    DWORD n;

    GetWindowTextW(g_address, typed, _countof(typed));
    p = typed;
    while (*p == L' ' || *p == L'"') p++;
    len = wcslen(p);
    while (len && (p[len - 1] == L' ' || p[len - 1] == L'"')) p[--len] = L'\0';
    if (!len) return;

    n = ExpandEnvironmentStringsW(p, expanded, _countof(expanded));
    if (!n || n > _countof(expanded)) return;
    p = expanded;
    if (wcslen(p) == 2 && p[1] == L':') {   /* "D:" 는 드라이브 루트 */
        wcscat_s(expanded, _countof(expanded), L"\\");
    } else if (g_root && PathIsRelativeW(p) && p[1] != L':') {
        joined = join_path(g_root, p);
        if (joined) p = joined;
    }
    if (navigate_to(p)) SetFocus(g_tree);   /* 실패하면 고쳐 칠 수 있게 남긴다 */
    free(joined);
}

static LRESULT CALLBACK address_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                     UINT_PTR id, DWORD_PTR data)
{
    (void)id; (void)data;
    if (msg == WM_KEYDOWN && wp == VK_RETURN) {
        go_to_address();
        return 0;
    }
    if (msg == WM_KEYDOWN && wp == VK_ESCAPE) {
        SetWindowTextW(hwnd, g_root ? g_root : L"");
        SetFocus(g_tree);
        return 0;
    }
    if (msg == WM_CHAR && (wp == L'\r' || wp == 27)) return 0;   /* 경고음 방지 */
    return DefSubclassProc(hwnd, msg, wp, lp);
}

/* ---------- 정렬 버튼: 펼친 폴더 줄마다, 바로 아래 항목에만 적용 ---------- */

/* sort-order.txt: Z-A인 폴더 경로를 한 줄에 하나씩 (UTF-8) */
static void load_sort_order(void)
{
    wchar_t file[MAX_PATH], *text, *line, *next = NULL;
    char *utf8;
    DWORD size, got = 0;
    HANDLE h;
    int len;

    if (!state_file(file, MAX_PATH, L"sort-order.txt")) return;
    h = CreateFileW(file, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    size = GetFileSize(h, NULL);
    utf8 = size && size < 1024 * 1024 ? malloc(size) : NULL;
    if (utf8 && !ReadFile(h, utf8, size, &got, NULL)) got = 0;
    CloseHandle(h);

    len = got ? MultiByteToWideChar(CP_UTF8, 0, utf8, got, NULL, 0) : 0;
    text = len ? malloc((len + 1) * sizeof *text) : NULL;
    if (text) {
        MultiByteToWideChar(CP_UTF8, 0, utf8, got, text, len);
        text[len] = L'\0';
        for (line = wcstok_s(text, L"\r\n", &next); line; line = wcstok_s(NULL, L"\r\n", &next))
            list_add(&g_descFolders, line);
        free(text);
    }
    free(utf8);
}

static void save_sort_order(void)
{
    wchar_t file[MAX_PATH];
    DWORD written;
    HANDLE h;
    int i;

    if (!state_file(file, MAX_PATH, L"sort-order.txt")) return;
    h = CreateFileW(file, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    for (i = 0; i < g_descFolders.count; i++) {
        const wchar_t *path = g_descFolders.items[i];
        int len = WideCharToMultiByte(CP_UTF8, 0, path, -1, NULL, 0, NULL, NULL);
        char *utf8 = len > 1 ? malloc(len) : NULL;
        if (!utf8) continue;
        WideCharToMultiByte(CP_UTF8, 0, path, -1, utf8, len, NULL, NULL);
        utf8[len - 1] = '\n';
        WriteFile(h, utf8, len, &written, NULL);
        free(utf8);
    }
    CloseHandle(h);
}

/* 펼쳐진 폴더에만 버튼이 있다 */
static BOOL sort_button_rect(HTREEITEM item, RECT *out)
{
    Node *n = node_of(item);
    RECT row, client;

    if (!n || !n->isDir ||
        !(TreeView_GetItemState(g_tree, item, TVIS_EXPANDED) & TVIS_EXPANDED) ||
        !TreeView_GetItemRect(g_tree, item, &row, FALSE))
        return FALSE;
    GetClientRect(g_tree, &client);
    out->right = client.right - MulDiv(6, g_dpi, 96);
    out->left = out->right - MulDiv(36, g_dpi, 96);
    out->top = row.top + MulDiv(2, g_dpi, 96);
    out->bottom = row.bottom - MulDiv(2, g_dpi, 96);
    return TRUE;
}

static void draw_sort_button(HDC dc, HTREEITEM item)
{
    RECT rc;
    HBRUSH brush;

    if (!sort_button_rect(item, &rc)) return;
    brush = CreateSolidBrush(RGB(62, 62, 66));
    FillRect(dc, &rc, brush);
    DeleteObject(brush);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, COLOR_TEXT);
    DrawTextW(dc, node_of(item)->descending ? L"Z-A" : L"A-Z", -1, &rc,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

/* 항목을 지우지 않고 순서만 바꿔서 펼친 상태와 선택이 유지된다 */
static int CALLBACK compare_nodes(LPARAM a, LPARAM b, LPARAM descending)
{
    const Node *x = (const Node *)a, *y = (const Node *)b;
    Entry ex, ey;

    g_sortDesc = (BOOL)descending;
    ex.name = PathFindFileNameW(x->path);
    ex.attr = x->isDir ? FILE_ATTRIBUTE_DIRECTORY : 0;
    ey.name = PathFindFileNameW(y->path);
    ey.attr = y->isDir ? FILE_ATTRIBUTE_DIRECTORY : 0;
    return compare_entries(&ex, &ey);
}

static void toggle_sort(HTREEITEM item)
{
    Node *n = node_of(item);
    TVSORTCB sort = { item, compare_nodes, 0 };
    int i;

    if (!n) return;
    n->descending = !n->descending;
    sort.lParam = n->descending;
    TreeView_SortChildrenCB(g_tree, &sort, 0);   /* 바로 아래만 */
    InvalidateRect(g_tree, NULL, TRUE);

    if (n->descending) {
        if (!list_has(&g_descFolders, n->path)) list_add(&g_descFolders, n->path);
    } else {
        for (i = 0; i < g_descFolders.count; i++) {
            if (_wcsicmp(g_descFolders.items[i], n->path)) continue;
            free(g_descFolders.items[i]);
            g_descFolders.items[i] = g_descFolders.items[--g_descFolders.count];
            break;
        }
    }
    save_sort_order();
}

/* 마우스가 정렬 버튼 위에 있으면 그 폴더를 반환한다 */
static HTREEITEM sort_button_item(void)
{
    TVHITTESTINFO ht = {0};
    DWORD pos = GetMessagePos();
    RECT rc;

    ht.pt.x = (short)LOWORD(pos);
    ht.pt.y = (short)HIWORD(pos);
    ScreenToClient(g_tree, &ht.pt);
    TreeView_HitTest(g_tree, &ht);
    if (ht.hItem && sort_button_rect(ht.hItem, &rc) && PtInRect(&rc, ht.pt))
        return ht.hItem;
    return NULL;
}

/* 창 끌기 처리. 가로로 스크롤하면 버튼 잔상이 남으므로 다시 그린다 */
static LRESULT CALLBACK tree_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                  UINT_PTR id, DWORD_PTR data)
{
    LRESULT r;
    (void)id; (void)data;

    /* 누른 채 끌면 창을 옮기고, 그냥 떼면 평소 클릭으로 처리한다 */
    if (msg == WM_LBUTTONDOWN) {
        POINT pt;
        pt.x = (short)LOWORD(lp);
        pt.y = (short)HIWORD(lp);
        ClientToScreen(hwnd, &pt);
        if (DragDetect(hwnd, pt)) {
            ReleaseCapture();
            SendMessageW(g_main, WM_NCLBUTTONDOWN, HTCAPTION, MAKELPARAM(pt.x, pt.y));
            return 0;
        }
        /* DragDetect가 가져간 버튼 떼기를 컨트롤에 다시 보낸다 */
        PostMessageW(hwnd, WM_LBUTTONUP, 0, lp);
    }

    if (msg == WM_KEYDOWN && wp == VK_BACK) {
        PostMessageW(g_main, WM_COMMAND, ID_BACK, 0);
        return 0;
    }
    if (msg == WM_CHAR && wp == L'\b') return 0;

    r = DefSubclassProc(hwnd, msg, wp, lp);
    if (msg == WM_HSCROLL || msg == WM_MOUSEHWHEEL || msg == WM_KEYDOWN)
        InvalidateRect(hwnd, NULL, FALSE);
    return r;
}

/* ---------- 새로 고침: 펼친 상태와 선택을 유지 ---------- */

static void collect_expanded(HTREEITEM item, PathList *list)
{
    for (; item; item = TreeView_GetNextSibling(g_tree, item)) {
        Node *n = node_of(item);
        if (n && n->isDir && (TreeView_GetItemState(g_tree, item, TVIS_EXPANDED) & TVIS_EXPANDED)) {
            list_add(list, n->path);
            collect_expanded(TreeView_GetChild(g_tree, item), list);
        }
    }
}

static void restore(HTREEITEM item, const PathList *expanded,
                    const wchar_t *selected, const wchar_t *top,
                    HTREEITEM *selItem, HTREEITEM *topItem)
{
    for (; item; item = TreeView_GetNextSibling(g_tree, item)) {
        Node *n = node_of(item);
        if (!n) continue;
        if (selected && !_wcsicmp(n->path, selected)) *selItem = item;
        if (top && !_wcsicmp(n->path, top)) *topItem = item;
        if (n->isDir && list_has(expanded, n->path)) {
            load_children(item);
            TreeView_Expand(g_tree, item, TVE_EXPAND);
            restore(TreeView_GetChild(g_tree, item), expanded, selected, top, selItem, topItem);
        }
    }
}

static void refresh(void)
{
    PathList expanded = {0};
    HTREEITEM selItem = NULL, topItem = NULL, root;
    Node *sel = node_of(TreeView_GetSelection(g_tree));
    Node *top = node_of(TreeView_GetFirstVisible(g_tree));
    wchar_t *selPath, *topPath;

    if (!g_root) return;
    selPath = sel ? _wcsdup(sel->path) : NULL;
    topPath = top ? _wcsdup(top->path) : NULL;
    collect_expanded(TreeView_GetRoot(g_tree), &expanded);

    SendMessageW(g_tree, WM_SETREDRAW, FALSE, 0);
    root = build_root();
    if (root && !list_has(&expanded, g_root))
        TreeView_Expand(g_tree, root, TVE_COLLAPSE);
    restore(root, &expanded, selPath, topPath, &selItem, &topItem);
    SendMessageW(g_tree, WM_SETREDRAW, TRUE, 0);

    if (selItem) TreeView_Select(g_tree, selItem, TVGN_CARET);
    if (topItem) TreeView_Select(g_tree, topItem, TVGN_FIRSTVISIBLE);
    InvalidateRect(g_tree, NULL, TRUE);

    list_free(&expanded);
    free(selPath);
    free(topPath);
}

/* ---------- 동작 ---------- */

static void open_file(const Node *n)
{
    SHELLEXECUTEINFOW sei = {0};
    wchar_t *dir = _wcsdup(n->path);

    if (dir) PathRemoveFileSpecW(dir);
    sei.cbSize = sizeof sei;
    sei.hwnd = g_main;
    sei.lpFile = n->path;
    sei.lpDirectory = dir;
    sei.nShow = SW_SHOWNORMAL;
    ShellExecuteExW(&sei);   /* 실패하면 Windows가 오류 창을 띄운다 */
    free(dir);
}

static BOOL navigate_to(const wchar_t *path);

static void choose_folder(void)
{
    IFileOpenDialog *dlg;
    IShellItem *item;
    DWORD options;
    wchar_t *path;

    if (FAILED(CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER,
                                &IID_IFileOpenDialog, (void **)&dlg)))
        return;
    IFileOpenDialog_GetOptions(dlg, &options);
    IFileOpenDialog_SetOptions(dlg, options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    IFileOpenDialog_SetTitle(dlg, L"Open Folder");
    IFileOpenDialog_SetOkButtonLabel(dlg, L"Select Folder");
    if (SUCCEEDED(IFileOpenDialog_Show(dlg, g_main)) &&
        SUCCEEDED(IFileOpenDialog_GetResult(dlg, &item))) {
        if (SUCCEEDED(IShellItem_GetDisplayName(item, SIGDN_FILESYSPATH, &path))) {
            navigate_to(path);
            CoTaskMemFree(path);
        }
        IShellItem_Release(item);
    }
    IFileOpenDialog_Release(dlg);
}

static void toggle_folder(HTREEITEM item)
{
    load_children(item);
    TreeView_Expand(g_tree, item, TVE_TOGGLE);
}

/* 마우스 아래의 항목. 펼침 화살표는 컨트롤이 직접 처리하므로 제외한다 */
static HTREEITEM clicked_item(void)
{
    TVHITTESTINFO ht = {0};
    DWORD pos = GetMessagePos();

    ht.pt.x = (short)LOWORD(pos);
    ht.pt.y = (short)HIWORD(pos);
    ScreenToClient(g_tree, &ht.pt);
    TreeView_HitTest(g_tree, &ht);
    return (ht.flags & (TVHT_ONITEM | TVHT_ONITEMRIGHT)) ? ht.hItem : NULL;
}

static LRESULT on_notify(NMHDR *hdr)
{
    if (hdr->hwndFrom != g_tree) return 0;

    switch (hdr->code) {
    case TVN_ITEMEXPANDINGW: {
        NMTREEVIEWW *tv = (NMTREEVIEWW *)hdr;
        if (tv->action == TVE_EXPAND) load_children(tv->itemNew.hItem);
        return 0;
    }
    case TVN_DELETEITEMW:
        free((Node *)((NMTREEVIEWW *)hdr)->itemOld.lParam);
        return 0;
    case NM_CUSTOMDRAW: {
        NMTVCUSTOMDRAW *cd = (NMTVCUSTOMDRAW *)hdr;
        if (cd->nmcd.dwDrawStage == CDDS_PREPAINT)
            return CDRF_NOTIFYITEMDRAW;
        if (cd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT)
            return CDRF_NOTIFYPOSTPAINT;
        if (cd->nmcd.dwDrawStage == CDDS_ITEMPOSTPAINT)
            draw_sort_button(cd->nmcd.hdc, (HTREEITEM)cd->nmcd.dwItemSpec);
        return CDRF_DODEFAULT;
    }
    case NM_CLICK:
    case NM_DBLCLK: {
        /* 폴더: 클릭할 때마다 펼치기/접기. 빠른 두 번째 클릭은 NM_DBLCLK로 온다 */
        HTREEITEM item;
        Node *n;
        item = sort_button_item();
        if (item) {
            free(g_clickedDir);
            g_clickedDir = NULL;
            toggle_sort(item);
            return 1;
        }
        /* 두 번째 클릭: 첫 클릭으로 펼치며 목록이 밀렸을 수 있으므로
           처음 클릭한 폴더로 들어간다 */
        if (hdr->code == NM_DBLCLK && g_clickedDir) {
            request_navigate(g_clickedDir);
            return 1;
        }
        free(g_clickedDir);
        g_clickedDir = NULL;
        item = clicked_item();
        n = node_of(item);
        if (!n) return 0;
        if (n->isDir) {
            if (hdr->code == NM_DBLCLK) { request_navigate(n->path); return 1; }
            g_clickedDir = _wcsdup(n->path);
            TreeView_Select(g_tree, item, TVGN_CARET);
            toggle_folder(item);
            return 1;   /* 컨트롤의 기본 더블클릭 동작을 막는다 */
        }
        if (hdr->code == NM_DBLCLK) { open_file(n); return 1; }
        return 0;
    }
    case NM_RETURN: {
        HTREEITEM item = TreeView_GetSelection(g_tree);
        Node *n = node_of(item);
        if (!n) return 0;
        if (n->isDir) request_navigate(n->path);
        else open_file(n);
        return 1;
    }
    }
    return 0;
}

/* ---------- 다크 테마 ---------- */

/* 메뉴와 스크롤바의 다크 모드는 uxtheme.dll의 문서화되지 않은 함수(번호 133, 135)를
   쓴다. 없는 Windows에서는 건너뛰고 밝은 색으로 남는다. */
typedef LONG (WINAPI *RtlGetVersionFn)(OSVERSIONINFOW *);
typedef BOOL (WINAPI *AllowDarkForWindowFn)(HWND, BOOL);
typedef int (WINAPI *SetPreferredAppModeFn)(int);

static void apply_dark_theme(HWND window, HWND tree)
{
    RtlGetVersionFn getVersion = (RtlGetVersionFn)
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    OSVERSIONINFOW os = { sizeof os };
    BOOL dark = TRUE;

    DwmSetWindowAttribute(window, 20 /* 제목 표시줄 다크 모드 */, &dark, sizeof dark);

    if (getVersion && !getVersion(&os) && os.dwBuildNumber >= 18362) {
        HMODULE ux = GetModuleHandleW(L"uxtheme.dll");
        SetPreferredAppModeFn setMode =
            (SetPreferredAppModeFn)GetProcAddress(ux, MAKEINTRESOURCEA(135));
        AllowDarkForWindowFn allow =
            (AllowDarkForWindowFn)GetProcAddress(ux, MAKEINTRESOURCEA(133));
        if (setMode) setMode(2);   /* 항상 다크 */
        if (allow) allow(tree, TRUE);
    }

    SetWindowTheme(tree, L"DarkMode_Explorer", NULL);
    TreeView_SetBkColor(tree, COLOR_BACK);
    TreeView_SetTextColor(tree, COLOR_TEXT);
}

/* ---------- 항상 위: exe 옆에 always-on-top.txt가 있으면 켜짐 ---------- */

static void set_topmost(BOOL on)
{
    g_topmost = on;
    SetWindowPos(g_main, on ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

static void load_topmost(void)
{
    wchar_t file[MAX_PATH];
    if (state_file(file, MAX_PATH, L"always-on-top.txt") &&
        GetFileAttributesW(file) != INVALID_FILE_ATTRIBUTES)
        set_topmost(TRUE);
}

static void toggle_topmost(void)
{
    wchar_t file[MAX_PATH];
    HANDLE h;

    set_topmost(!g_topmost);
    if (!state_file(file, MAX_PATH, L"always-on-top.txt")) return;
    if (!g_topmost) {
        DeleteFileW(file);
        return;
    }
    h = CreateFileW(file, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
}

/* ---------- 모두 접기 ---------- */

/* item 아래를 모두 접는다. 열린 폴더(루트) 자체는 펼친 채 둔다 */
static void collapse_all(HTREEITEM item)
{
    HTREEITEM child;
    for (child = TreeView_GetChild(g_tree, item); child;
         child = TreeView_GetNextSibling(g_tree, child))
        collapse_all(child);
    if (item != TreeView_GetRoot(g_tree))
        TreeView_Expand(g_tree, item, TVE_COLLAPSE);
}

/* ---------- 항목 메뉴 ---------- */

/* Windows 탐색기를 열고 해당 항목을 선택한다 */
static void reveal_in_explorer(const wchar_t *path)
{
    PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(path);
    if (!pidl) {
        MessageBoxW(g_main, L"Cannot reveal this item.", APP_TITLE, MB_ICONWARNING);
        return;
    }
    SHOpenFolderAndSelectItems(pidl, 0, NULL, 0);
    ILFree(pidl);
}

static void copy_text(const wchar_t *text)
{
    size_t bytes = (wcslen(text) + 1) * sizeof *text;
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    void *p = mem ? GlobalLock(mem) : NULL;

    if (p) {
        memcpy(p, text, bytes);
        GlobalUnlock(mem);
        if (OpenClipboard(g_main)) {
            EmptyClipboard();
            if (SetClipboardData(CF_UNICODETEXT, mem)) mem = NULL;   /* 소유권 이전 */
            CloseClipboard();
        }
    }
    if (mem) GlobalFree(mem);
}

/* 열린 폴더 기준 경로. 열린 폴더 자체는 "." */
static const wchar_t *relative_path(const wchar_t *path)
{
    const wchar_t *rel = path + wcslen(g_root);
    while (*rel == L'\\') rel++;
    return *rel ? rel : L".";
}

/* 오른쪽 클릭(또는 메뉴 키)으로 여는 메뉴 */
static void show_context_menu(LPARAM lp)
{
    HTREEITEM item = NULL;
    Node *node;
    HMENU menu;
    POINT pt;
    int cmd;

    if (lp == (LPARAM)-1) {   /* 키보드로 열면 좌표가 없다: 선택 항목 아래에 띄운다 */
        RECT rc = {0};
        item = TreeView_GetSelection(g_tree);
        if (item) TreeView_GetItemRect(g_tree, item, &rc, TRUE);
        pt.x = rc.left;
        pt.y = rc.bottom;
        ClientToScreen(g_tree, &pt);
    } else {
        TVHITTESTINFO ht = {0};
        pt.x = (short)LOWORD(lp);
        pt.y = (short)HIWORD(lp);
        ht.pt = pt;
        ScreenToClient(g_tree, &ht.pt);
        TreeView_HitTest(g_tree, &ht);
        if (ht.flags & (TVHT_ONITEM | TVHT_ONITEMRIGHT | TVHT_ONITEMINDENT | TVHT_ONITEMBUTTON))
            item = ht.hItem;
    }

    menu = CreatePopupMenu();
    if (!menu) return;
    if (item) {
        TreeView_Select(g_tree, item, TVGN_CARET);
        AppendMenuW(menu, MF_STRING, ID_REVEAL, L"Reveal in File Explorer");
    }
    AppendMenuW(menu, MF_STRING, ID_COLLAPSE, L"Collapse All");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    if (item) {
        AppendMenuW(menu, MF_STRING, ID_COPY, L"Copy Path");
        AppendMenuW(menu, MF_STRING, ID_COPY_REL, L"Copy Relative Path");
        AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    }
    AppendMenuW(menu, MF_STRING, ID_OPEN, L"Open Folder...\tCtrl+O");
    AppendMenuW(menu, MF_STRING, ID_REFRESH, L"Refresh\tF5");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING | (g_topmost ? MF_CHECKED : 0), ID_TOPMOST, L"Always on Top");
    g_menuOpen = TRUE;   /* 메뉴가 떠 있는 동안 item이 지워지지 않게 한다 */
    cmd = TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD, pt.x, pt.y, 0, g_main, NULL);
    g_menuOpen = FALSE;
    DestroyMenu(menu);

    node = node_of(item);
    switch (cmd) {
    case ID_COLLAPSE:   /* 어디서 눌러도 트리 전체를 접는다 */
        if (TreeView_GetRoot(g_tree)) {
            collapse_all(TreeView_GetRoot(g_tree));
            InvalidateRect(g_tree, NULL, TRUE);
        }
        break;
    case ID_REVEAL:   if (node) reveal_in_explorer(node->path); break;
    case ID_COPY:     if (node) copy_text(node->path); break;
    case ID_COPY_REL: if (node) copy_text(relative_path(node->path)); break;
    case ID_TOPMOST:  toggle_topmost(); break;
    case ID_OPEN:
    case ID_REFRESH:  SendMessageW(g_main, WM_COMMAND, cmd, 0); break;
    }
}

/* ---------- 창 위치와 크기: exe 옆의 window.txt ---------- */

/* "left top right bottom maximized" */
static void save_window(HWND hwnd)
{
    WINDOWPLACEMENT wp = { sizeof wp };
    wchar_t file[MAX_PATH];
    char text[80];
    RECT *r = &wp.rcNormalPosition;
    DWORD written;
    HANDLE h;
    int len;

    if (!GetWindowPlacement(hwnd, &wp) || !state_file(file, MAX_PATH, L"window.txt")) return;
    len = sprintf_s(text, sizeof text, "%ld %ld %ld %ld %d", r->left, r->top, r->right, r->bottom,
                    wp.showCmd == SW_SHOWMAXIMIZED ||
                    (wp.showCmd == SW_SHOWMINIMIZED && (wp.flags & WPF_RESTORETOMAXIMIZED)));
    h = CreateFileW(file, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    WriteFile(h, text, len, &written, NULL);
    CloseHandle(h);
}

/* 저장된 자리를 숨긴 창에 적용하고, 표시할 때 쓸 값을 돌려준다.
   화면 밖이 된 위치는 SetWindowPlacement가 보이는 곳으로 옮긴다 */
static int load_window(HWND hwnd, int show)
{
    WINDOWPLACEMENT wp = { sizeof wp };
    wchar_t file[MAX_PATH];
    char text[80] = {0};
    long l, t, r, b;
    int maximized;
    DWORD got = 0;
    HANDLE h;

    if (!state_file(file, MAX_PATH, L"window.txt")) return show;
    h = CreateFileW(file, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return show;
    if (!ReadFile(h, text, sizeof text - 1, &got, NULL)) got = 0;
    CloseHandle(h);
    text[got] = '\0';
    if (sscanf_s(text, "%ld %ld %ld %ld %d", &l, &t, &r, &b, &maximized) != 5 ||
        r - l < 100 || b - t < 100)
        return show;

    SetRect(&wp.rcNormalPosition, l, t, r, b);
    wp.showCmd = SW_HIDE;
    SetWindowPlacement(hwnd, &wp);
    return maximized ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
}

/* ---------- 위 줄: 뒤로·앞으로·상위 폴더 버튼과 주소창 ---------- */

static int scaled(int v) { return MulDiv(v, g_dpi, 96); }

/* 주소창 배경 칸. 입력 컨트롤은 이 안에 세로 가운데로 놓는다 */
static RECT field_rect(int width)
{
    RECT r;
    SetRect(&r, scaled(86), scaled(4), width - scaled(6), scaled(BAR_HEIGHT - 4));
    return r;
}

static void layout(int width, int height)
{
    RECT f = field_rect(width), font = {0};
    HDC dc = GetDC(g_address);
    HGDIOBJ old = SelectObject(dc, g_font);
    int h;

    DrawTextW(dc, L"Ag", -1, &font, DT_CALCRECT | DT_SINGLELINE);
    SelectObject(dc, old);
    ReleaseDC(g_address, dc);
    h = font.bottom;

    MoveWindow(g_backButton, scaled(4), scaled(4), scaled(26), scaled(BAR_HEIGHT - 8), TRUE);
    MoveWindow(g_forwardButton, scaled(30), scaled(4), scaled(26), scaled(BAR_HEIGHT - 8), TRUE);
    MoveWindow(g_up, scaled(56), scaled(4), scaled(26), scaled(BAR_HEIGHT - 8), TRUE);
    MoveWindow(g_address, f.left + scaled(6), f.top + (f.bottom - f.top - h) / 2,
               f.right - f.left - scaled(12), h, TRUE);
    MoveWindow(g_tree, 0, scaled(BAR_HEIGHT), width, height - scaled(BAR_HEIGHT), TRUE);
    InvalidateRect(g_main, NULL, TRUE);
    InvalidateRect(g_tree, NULL, FALSE);   /* 정렬 버튼 위치가 바뀐다 */
}

static void draw_bar_button(const DRAWITEMSTRUCT *d)
{
    HBRUSH brush = CreateSolidBrush(d->itemState & ODS_SELECTED ? COLOR_FIELD : COLOR_BACK);
    RECT rc = d->rcItem;

    FillRect(d->hDC, &rc, brush);
    DeleteObject(brush);
    SetBkMode(d->hDC, TRANSPARENT);
    SetTextColor(d->hDC, d->itemState & ODS_DISABLED ? RGB(100, 100, 100) : COLOR_TEXT);
    SelectObject(d->hDC, g_font);
    DrawTextW(d->hDC, d->CtlID == ID_BACK ? L"\x2190" :
                       d->CtlID == ID_FORWARD ? L"\x2192" : L"\x2191", -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) layout(LOWORD(lp), HIWORD(lp));
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        RECT client, field;
        HDC dc = BeginPaint(hwnd, &ps);
        HBRUSH brush = CreateSolidBrush(COLOR_FIELD);
        GetClientRect(hwnd, &client);
        field = field_rect(client.right);
        FillRect(dc, &field, brush);
        DeleteObject(brush);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_CTLCOLOREDIT: {
        static HBRUSH field;
        if (!field) field = CreateSolidBrush(COLOR_FIELD);
        SetTextColor((HDC)wp, COLOR_TEXT);
        SetBkColor((HDC)wp, COLOR_FIELD);
        return (LRESULT)field;
    }
    case WM_DRAWITEM:
        draw_bar_button((const DRAWITEMSTRUCT *)lp);
        return TRUE;
    case WM_LBUTTONDOWN:   /* 위 줄의 빈 곳을 끌면 창이 움직인다 */
        SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
        return 0;
    case WM_NAVIGATE:
        navigate_to((wchar_t *)lp);
        free((wchar_t *)lp);
        SetFocus(g_tree);
        return 0;
    case WM_SETFOCUS:
        SetFocus(g_tree);
        return 0;
    case WM_TIMER:
        if (wp == TIMER_SYNC && !g_menuOpen) {
            KillTimer(hwnd, TIMER_SYNC);
            g_pending = FALSE;
            apply_changes();
        }
        return 0;
    case WM_CONTEXTMENU:
        show_context_menu(lp);
        return 0;
    case WM_NOTIFY:
        return on_notify((NMHDR *)lp);
    case WM_COMMAND:
        if (g_address && (HWND)lp == g_address) return 0;   /* 입력 알림 */
        switch (LOWORD(wp)) {
        case ID_UP:      go_up(); return 0;
        case ID_BACK:    go_history(&g_back, &g_forward); return 0;
        case ID_FORWARD: go_history(&g_forward, &g_back); return 0;
        case ID_ADDRESS:
            SetFocus(g_address);
            SendMessageW(g_address, EM_SETSEL, 0, -1);
            return 0;
        case ID_OPEN:    choose_folder(); return 0;
        case ID_REFRESH: refresh(); return 0;
        }
        break;
    case WM_EXITSIZEMOVE:   /* 옮기거나 크기를 바꾼 직후 */
    case WM_ENDSESSION:     /* Windows를 끌 때 */
        save_window(hwnd);
        return 0;
    case WM_DESTROY:
        save_window(hwnd);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmd, int show)
{
    INITCOMMONCONTROLSEX icc = { sizeof icc, ICC_TREEVIEW_CLASSES };
    ACCEL accel[] = {
        { FCONTROL | FVIRTKEY, 'O', ID_OPEN },
        { FVIRTKEY, VK_F5, ID_REFRESH },
        { FVIRTKEY, VK_F4, ID_ADDRESS },
        { FALT | FVIRTKEY, VK_UP, ID_UP },
        { FALT | FVIRTKEY, VK_LEFT, ID_BACK },
        { FALT | FVIRTKEY, VK_RIGHT, ID_FORWARD },
    };
    WNDCLASSW wc = {0};
    NONCLIENTMETRICSW ncm = { sizeof ncm };
    SHFILEINFOW sfi = {0};
    HIMAGELIST icons;
    HACCEL haccel;
    MSG msg = {0};
    wchar_t **argv;
    int argc, dpi;
    HDC dc;

    (void)prev; (void)cmd;
    SetProcessDPIAware();
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    InitCommonControlsEx(&icc);

    dc = GetDC(NULL);
    dpi = GetDeviceCaps(dc, LOGPIXELSX);
    ReleaseDC(NULL, dc);

    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hIcon = LoadIconW(NULL, IDI_APPLICATION);
    wc.hbrBackground = CreateSolidBrush(COLOR_BACK);
    wc.lpszClassName = L"TreeExplorer";
    RegisterClassW(&wc);

    g_main = CreateWindowExW(0, wc.lpszClassName, APP_TITLE,
                             WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                             CW_USEDEFAULT, CW_USEDEFAULT,
                             MulDiv(380, dpi, 96), MulDiv(700, dpi, 96),
                             NULL, NULL, inst, NULL);
    g_tree = CreateWindowExW(0, WC_TREEVIEWW, L"",
                             WS_CHILD | WS_VISIBLE | TVS_HASBUTTONS | TVS_SHOWSELALWAYS |
                             TVS_FULLROWSELECT | TVS_TRACKSELECT | TVS_DISABLEDRAGDROP,
                             0, 0, 0, 0, g_main, NULL, inst, NULL);
    if (!g_main || !g_tree) return 1;

    g_up = CreateWindowExW(0, L"BUTTON", L"Up", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                           0, 0, 0, 0, g_main, (HMENU)(UINT_PTR)ID_UP, inst, NULL);
    g_backButton = CreateWindowExW(0, L"BUTTON", L"Back",
                                   WS_CHILD | WS_VISIBLE | WS_DISABLED | BS_OWNERDRAW,
                                   0, 0, 0, 0, g_main, (HMENU)(UINT_PTR)ID_BACK, inst, NULL);
    g_forwardButton = CreateWindowExW(0, L"BUTTON", L"Forward",
                                      WS_CHILD | WS_VISIBLE | WS_DISABLED | BS_OWNERDRAW,
                                      0, 0, 0, 0, g_main, (HMENU)(UINT_PTR)ID_FORWARD, inst, NULL);
    g_address = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                                0, 0, 0, 0, g_main, NULL, inst, NULL);
    if (!g_up || !g_address) return 1;
    SetWindowSubclass(g_address, address_proc, 1, 0);
    g_dpi = dpi;
    load_sort_order();
    SetWindowSubclass(g_tree, tree_proc, 1, 0);
    apply_dark_theme(g_main, g_tree);
    TreeView_SetExtendedStyle(g_tree, TVS_EX_DOUBLEBUFFER, TVS_EX_DOUBLEBUFFER);
    if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0)) {
        g_font = CreateFontIndirectW(&ncm.lfMessageFont);
        SendMessageW(g_tree, WM_SETFONT, (WPARAM)g_font, FALSE);
        SendMessageW(g_address, WM_SETFONT, (WPARAM)g_font, FALSE);
    }
    icons = (HIMAGELIST)SHGetFileInfoW(L"C:\\", 0, &sfi, sizeof sfi,
                                       SHGFI_SYSICONINDEX | SHGFI_SMALLICON);
    TreeView_SetImageList(g_tree, icons, TVSIL_NORMAL);
    TreeView_SetItemHeight(g_tree, MulDiv(22, dpi, 96));

    load_topmost();
    ShowWindow(g_main, load_window(g_main, show));
    UpdateWindow(g_main);

    g_overlapped.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);

    argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc > 1) {
        set_root(argv[1]);
    } else {
        wchar_t *last = load_last_folder();
        if (last) set_root(last);
        else choose_folder();
        free(last);
    }
    LocalFree(argv);
    SetFocus(g_tree);

    haccel = CreateAcceleratorTableW(accel, _countof(accel));
    /* 창 메시지와 변경 알림을 함께 기다린다 (스레드 없음) */
    for (;;) {
        DWORD watching = g_watch != INVALID_HANDLE_VALUE;
        DWORD signaled = MsgWaitForMultipleObjects(watching, &g_overlapped.hEvent,
                                                   FALSE, INFINITE, QS_ALLINPUT);
        if (signaled == WAIT_FAILED) break;
        if (watching && signaled == WAIT_OBJECT_0) on_change();
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) goto done;
            if (!TranslateAcceleratorW(g_main, haccel, &msg)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
    }
done:
    stop_watch();
    CloseHandle(g_overlapped.hEvent);

    DestroyAcceleratorTable(haccel);
    DeleteObject(g_font);
    free(g_root);
    free(g_clickedDir);
    list_free(&g_back);
    list_free(&g_forward);
    CoUninitialize();
    return (int)msg.wParam;
}
