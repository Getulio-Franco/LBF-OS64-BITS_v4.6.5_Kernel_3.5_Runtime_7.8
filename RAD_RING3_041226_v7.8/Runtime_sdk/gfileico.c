/* ============================================================================
   GERENCIADOR DE ARQUIVOS v1.6 - LBF-OS64BITS
   Nativo Ring 3 - sem libc

   Correcao v1.6 (arrasto de selecao nos Edits/Memo):
   O mouse_hold_timer engolia os eventos de arrasto. Como o Explorer reenvia
   has_click_event a cada ~10ms enquanto o botao esta segurado, e o timer
   so liberava a cada 2 frames, dois de cada tres movimentos eram descartados.
   Pior: quando o timer zerava chamava GUI_MouseRelease, matando o arrasto.
   Resultado: o cursor andava mas a ancora era resetada a cada passo, entao
   nada ficava selecionado.

   Agora:
   - Edits/Memo: TODO evento passa, sem timer (igual o Editor de Texto faz
     na area de desenho)
   - Botoes: debounce mantido
   - GUI_MouseRelease so apos 3 frames SEM evento nenhum (~48ms)

   Tambem: DebugMemo com fundo branco (texto preto legivel).
============================================================================ */

#include "sdk/libgui.h"
#include "../system/graphics.h"
#include "../gui/wm.h"
#include "../system/string.h"
#include "../system/sysutils.h"
#include "../system/liblib.h"
#include "components/TOS_IPC.h"

void gui_draw_form(TForm* form);
void gui_render_form(TForm* form);
extern void events_process_mouse(int x, int y, int pressed, int button);
extern void* g_focused_control;

#define WIN_W 760
#define WIN_H 600
#define ATTR_DIR 0x10
#define KEY_UP 17
#define KEY_DOWN 18
#define KEY_F5 133
#define KEY_DEL 127
#define DBLCLICK_TICKS 45

/* [NOVO v1.6] Release por quiet frames */
#define MOUSE_QUIET_RELEASE 3

int my_app_slot = -1;
TGUIEnvironment MyApp;

TGUIControl *PathEdit, *FilterEdit, *GoButton, *BtnRefresh, *BtnUp;
TGUIControl *FileList, *ActionEdit, *BtnNewDir, *BtnRename, *BtnCopy, *BtnDel;
TGUIControl *ExecEdit, *BtnExecutar, *PreviewBox, *LblPreview, *LabelStatus, *DebugMemo;

static char g_sel_name[64] = {0};
static uint8_t g_sel_attr = 0;
static int g_last_idx = -1, g_last_tick = 0, g_now_tick = 0;
static bool g_preview_on = false;

static void Carregar_Diretorio(const char* path);
void Log_Debug(const char* msg);
static void Flush_Grafico_Janela(void); 

static void Label_SetText(TGUIControl* lbl, const char* text) {
    if (lbl && lbl->KernelHandle && text)
        gui_set_prop((void*)lbl->KernelHandle, PROP_CAPTION, (uintptr_t)text);
}

static const char* edit_text(TGUIControl* e) {
    const char* t = e ? GUI_Edit_GetText(e) : NULL;
    return t ? t : "";
}

static void copy_edit(char* out, size_t n, TGUIControl* e) {
    if (!out || n == 0) return;
    strncpy(out, edit_text(e), n - 1);
    out[n - 1] = '\0';
}

void Log_Debug(const char* msg) {
    if (DebugMemo && msg) {
        GUI_Memo_AddStr(DebugMemo, msg);
        GUI_Memo_AddStr(DebugMemo, "\n");
        GUI_Memo_SetScroll(DebugMemo, 9999);
    }
}

static bool ends_ci(const char* s, const char* suf) {
    if (!s || !suf) return false;
    size_t ls = strlen(s), lf = strlen(suf);
    if (lf > ls) return false;
    const char* t = s + ls - lf;
    for (size_t i = 0; i < lf; i++) {
        char c1 = t[i], c2 = suf[i];
        if (c1 >= 'a' && c1 <= 'z') c1 -= 32;
        if (c2 >= 'a' && c2 <= 'z') c2 -= 32;
        if (c1 != c2) return false;
    }
    return true;
}

static bool has_ci(const char* hay, const char* needle) {
    if (!needle || !needle[0]) return true;
    if (!hay) return false;
    int lh = strlen(hay), ln = strlen(needle);
    if (ln > lh) return false;
    for (int i = 0; i <= lh - ln; i++) {
        bool ok = true;
        for (int j = 0; j < ln; j++) {
            char c1 = hay[i+j], c2 = needle[j];
            if (c1 >= 'a' && c1 <= 'z') c1 -= 32;
            if (c2 >= 'a' && c2 <= 'z') c2 -= 32;
            if (c1 != c2) { ok = false; break; }
        }
        if (ok) return true;
    }
    return false;
}

static void format_bytes(char* out, size_t n, uint32_t bytes) {
    char num[32]; const char* unit = " B";
    if (bytes >= 1048576) { UIntToStr(bytes / 1048576, num); unit = " MB"; }
    else if (bytes >= 1024) { UIntToStr(bytes / 1024, num); unit = " KB"; }
    else { UIntToStr(bytes, num); }
    strncpy(out, num, n - 1); out[n - 1] = '\0';
    strncat(out, unit, n - strlen(out) - 1);
}

static bool is_sep(char c) { return c == '/' || c == '\\'; }

static void path_join(char* out, size_t n, const char* base, const char* name) {
    strncpy(out, base ? base : "C:/", n - 1); out[n - 1] = '\0';
    size_t len = strlen(out);
    if (len > 0 && !is_sep(out[len - 1])) strncat(out, "/", n - len - 1);
    if (name) { while (*name && is_sep(*name)) name++; strncat(out, name, n - strlen(out) - 1); }
}

static void path_parent(char* out, size_t n, const char* cur) {
    strncpy(out, cur ? cur : "C:/", n - 1); out[n - 1] = '\0';
    int len = strlen(out);
    while (len > 0 && is_sep(out[len - 1])) out[--len] = '\0';
    while (len > 0 && !is_sep(out[len - 1])) len--;
    if (len <= 2) strncpy(out, "C:/", n - 1); else out[len] = '\0';
    out[n - 1] = '\0';
}

static void path_canon(char* out, size_t n, const char* in) {
    if (!in || !in[0]) { strncpy(out, "C:/", n - 1); out[n - 1] = '\0'; return; }
    char tmp[256];
    if (in[0] && in[1] == ':') { strncpy(tmp, in, 255); tmp[0] = 'C'; }
    else if (is_sep(in[0])) { strncpy(tmp, "C:/", 255); strncat(tmp, in + 1, 255 - strlen(tmp)); }
    else { strncpy(tmp, "C:/", 255); strncat(tmp, in, 255 - strlen(tmp)); }
    tmp[255] = '\0';
    for (char* p = tmp; *p; p++) if (*p == '\\') *p = '/';
    size_t len = strlen(tmp);
    while (len > 3 && tmp[len - 1] == '/') tmp[--len] = '\0';
    strncpy(out, tmp, n - 1); out[n - 1] = '\0';
}

static void resolve_path(char* out, size_t n, const char* cur, const char* input) {
    if (!input || !input[0]) { path_canon(out, n, cur); return; }
    if ((input[0] && input[1] == ':') || is_sep(input[0])) { path_canon(out, n, input); return; }
    char tmp[256]; path_join(tmp, sizeof(tmp), cur, input); path_canon(out, n, tmp);
}

static const char* leaf_of(const char* path) {
    const char* last = NULL;
    for (const char* p = path; *p; p++) if (is_sep(*p)) last = p;
    return last ? last + 1 : path;
}

static int fs_root(void) { int r = sys_fat_chdir("/"); if (r != 0) r = sys_fat_chdir("0:/"); return r; }

static bool fs_walk(const char* clean) {
    if (fs_root() != 0) return false;
    const char* p = clean;
    if (p[0] && p[1] == ':') p += 2;
    while (*p && is_sep(*p)) p++;
    while (*p) {
        char comp[64]; int i = 0;
        while (*p && !is_sep(*p) && i < 63) comp[i++] = *p++;
        comp[i] = '\0'; while (*p && is_sep(*p)) p++;
        if (!comp[0] || strcmp(comp, ".") == 0) continue;
        if (strcmp(comp, "..") == 0) return false;
        if (sys_fat_chdir(comp) != 0) return false;
    }
    return true;
}

static bool fs_parent_of(const char* clean) {
    char dir[256]; strncpy(dir, clean, 255); dir[255] = '\0';
    char* last = NULL;
    for (char* p = dir; *p; p++) if (is_sep(*p)) last = p;
    if (last) *last = '\0'; else dir[0] = '\0';
    return fs_walk(dir);
}

static void Clear_Selection(void) {
    g_sel_name[0] = '\0'; g_sel_attr = 0;
    if (FileList) GUI_ListView_SetIndex(FileList, -1);
}

static void Carregar_Diretorio(const char* path) {
    if (!FileList) return;
    char canon[256]; path_canon(canon, sizeof(canon), path);
    GUI_ListView_Clear(FileList); Clear_Selection();
    if (!fs_walk(canon)) { Label_SetText(LabelStatus, "Erro: caminho inacessivel."); fs_root(); return; }

    bool is_root = strcmp(canon, "C:/") == 0 || strcmp(canon, "0:/") == 0 || strcmp(canon, "/") == 0;
    if (!is_root) GUI_ListView_AddItem(FileList, "..", 0, ATTR_DIR);

    char filter[64]; copy_edit(filter, sizeof(filter), FilterEdit);
    while (filter[0] == ' ') { char* p = filter; while(*p) { *p = *(p+1); p++; } }

    char nome[64]; file_info_t md; int idx = 0, itens = 0, pastas = 0; uint32_t total = 0;
    while (sys_fat_readdir(idx, nome, &md) == 1) {
        if (strcmp(nome, ".") != 0 && strcmp(nome, "..") != 0) {
            if (filter[0] == '\0' || has_ci(nome, filter)) {
                GUI_ListView_AddItem(FileList, nome, md.size, md.attributes);
                itens++; if (md.attributes & ATTR_DIR) pastas++; else total += md.size;
            }
        }
        if (++idx > 2048) break;
    }
    fs_root();

    char sz[32], ni[16], np[16], st[256];
    format_bytes(sz, sizeof(sz), total); IntToStr(itens, ni); IntToStr(pastas, np);
    st[0] = '\0'; strcat(st, ni); strcat(st, " itens | "); strcat(st, np); strcat(st, " pastas | ");
    strcat(st, sz); strcat(st, " | "); strcat(st, canon);
    Label_SetText(LabelStatus, st);
    GUI_Edit_SetText(PathEdit, canon);
}

static void Go_Up(void) { char novo[256]; path_parent(novo, sizeof(novo), edit_text(PathEdit)); Carregar_Diretorio(novo); }
static void OnGo(void* s) { (void)s; Carregar_Diretorio(edit_text(PathEdit)); }
static void OnRefresh(void* s) { (void)s; Carregar_Diretorio(edit_text(PathEdit)); }
static void OnUp(void* s) { (void)s; Go_Up(); }

static void Op_NewDir(void) {
    char input[256]; copy_edit(input, sizeof(input), ActionEdit);
    while (input[0] == ' ') { char* p = input; while(*p) { *p = *(p+1); p++; } }
    if (!input[0]) return;
    char cur[256], full[256]; copy_edit(cur, sizeof(cur), PathEdit); resolve_path(full, sizeof(full), cur, input);
    const char* target = full; if (target[0] && target[1] == ':') target += 2; while (*target == '/') target++;
    if (!fs_parent_of(target)) { fs_root(); return; }
    int res = sys_fat_mkdir(leaf_of(target)); if (res != 0) { fs_root(); res = sys_fat_mkdir(target); }
    fs_root(); Carregar_Diretorio(cur); if (res == 0) GUI_Edit_SetText(ActionEdit, "");
}
static void OnNewDir(void* s) { (void)s; Op_NewDir(); }

static void Op_Delete(void) {
    char target[256]; copy_edit(target, sizeof(target), ActionEdit);
    if (!target[0]) { if (!g_sel_name[0]) return; strncpy(target, g_sel_name, 255); target[255] = '\0'; }
    if (strcmp(target, "..") == 0) return;
    char cur[256], full[256]; copy_edit(cur, sizeof(cur), PathEdit); resolve_path(full, sizeof(full), cur, target);
    const char* clean = full; if (clean[0] && clean[1] == ':') clean += 2; while (*clean == '/') clean++;
    if (!fs_parent_of(clean)) { fs_root(); return; }
    int res = sys_fat_rm(leaf_of(clean)); if (res != 0) { fs_root(); res = sys_fat_rm(clean); }
    fs_root(); Carregar_Diretorio(cur); if (res == 0) { GUI_Edit_SetText(ActionEdit, ""); Clear_Selection(); }
}
static void OnDelete(void* s) { (void)s; Op_Delete(); }

/* ============================================================================
   Op_Exec v1.7 — executa e traz a janela nova para frente COM foco

   Mesmo padrao do tarefa.c:
   1) lista os PIDs que ja existiam antes do exec
   2) sys_exec (leaf, com fallback para o caminho completo)
   3) espera o slot novo aparecer (o sys_exec retorna antes de o app
      registrar a janela IPC)
   4) escreve DIRETO em raise_request + active_focus_slot

   Os dois campos sao necessarios: raise_request move o z_stack no Explorer,
   active_focus_slot da o teclado. Escrever so no segundo deixa a janela
   com foco mas atras das outras.

   Todos os caminhos de abertura passam por aqui: botao Executar, Enter no
   ExecEdit, duplo clique em .ELF na lista, e Enter com a lista focada.
============================================================================ */
static void Op_Exec(void) {
    char input[256]; copy_edit(input, sizeof(input), ExecEdit);
    if (!input[0]) return;

    char cur[256], full[256];
    copy_edit(cur, sizeof(cur), PathEdit);
    resolve_path(full, sizeof(full), cur, input);

    const char* clean = full;
    if (clean[0] && clean[1] == ':') clean += 2;
    while (*clean == '/') clean++;

    if (!fs_parent_of(clean)) { fs_root(); return; }

    /* --- 1. PIDs que JA existiam antes do exec --- */
    uint64_t pids_antes[MAX_EXTERNAL_APPS];
    int n_antes = 0;

    ipc_lock(&IPC_CONTROL->lock);
    for (int s = 5; s < MAX_EXTERNAL_APPS; s++) {
        if (IPC_WINDOW_LIST[s].pid != 0 && n_antes < MAX_EXTERNAL_APPS) {
            pids_antes[n_antes++] = IPC_WINDOW_LIST[s].pid;
        }
    }
    ipc_unlock(&IPC_CONTROL->lock);

    /* --- 2. Executa: leaf primeiro, caminho completo como fallback --- */
    char nome_leaf[64];
    strncpy(nome_leaf, leaf_of(clean), 63);
    nome_leaf[63] = '\0';

    char caminho_full[256];
    strncpy(caminho_full, clean, 255);
    caminho_full[255] = '\0';

    int res = sys_exec(nome_leaf);
    if (res != 0) { fs_root(); res = sys_exec(caminho_full); }
    fs_root();

    if (res != 0) {
        char m[192], num[16];
        strcpy(m, "EXEC falhou: ");
        strncat(m, nome_leaf, sizeof(m) - strlen(m) - 1);
        strcat(m, " (rc ");
        IntToStr(res, num);
        strncat(m, num, sizeof(m) - strlen(m) - 1);
        strcat(m, ")");
        Log_Debug(m);
        Flush_Grafico_Janela();
        return;
    }

    GUI_Edit_SetText(ExecEdit, "");

    {
        char m[192];
        strcpy(m, "EXEC ok: ");
        strncat(m, nome_leaf, sizeof(m) - strlen(m) - 1);
        strcat(m, " - aguardando janela...");
        Log_Debug(m);
        Flush_Grafico_Janela();
    }

    /* --- 3. Espera a janela nova e escreve nos DOIS campos --- */
    int slot_novo = -1;

    for (int tentativa = 0; tentativa < 60; tentativa++) {
        sys_sleep(16);

        ipc_lock(&IPC_CONTROL->lock);

        for (int s = 5; s < MAX_EXTERNAL_APPS; s++) {
            if (IPC_WINDOW_LIST[s].pid == 0) continue;
            if (!IPC_WINDOW_LIST[s].is_active) continue;

            bool ja_existia = false;
            for (int i = 0; i < n_antes; i++) {
                if (pids_antes[i] == IPC_WINDOW_LIST[s].pid) { ja_existia = true; break; }
            }
            if (ja_existia) continue;

            slot_novo = s;
            break;
        }

        if (slot_novo >= 0) {
            IPC_CONTROL->raise_request     = slot_novo;
            IPC_CONTROL->active_focus_slot = slot_novo;
            ipc_unlock(&IPC_CONTROL->lock);
            break;
        }

        ipc_unlock(&IPC_CONTROL->lock);
    }

    /* --- 4. Feedback no log --- */
    {
        char m[192], num[16];
        if (slot_novo >= 0) {
            strcpy(m, "Janela na frente, slot ");
            IntToStr(slot_novo, num);
            strncat(m, num, sizeof(m) - strlen(m) - 1);
        } else {
            strcpy(m, "Janela nao apareceu no prazo (app sem GUI?)");
        }
        Log_Debug(m);
        Flush_Grafico_Janela();
    }
}
static void OnExec(void* s) { (void)s; Op_Exec(); }

static void split_args(const char* in, char* a1, char* a2, size_t n) {
    a1[0] = a2[0] = '\0'; if (!in) return;
    while (*in == ' ' || *in == '\t') in++;
    size_t i = 0; while (*in && *in != ' ' && *in != '\t' && i < n - 1) a1[i++] = *in++; a1[i] = '\0';
    while (*in == ' ' || *in == '\t') in++; strncpy(a2, in, n - 1); a2[n - 1] = '\0';
}

static void Op_CopyOrRename(bool is_rename) {
    char input[256]; copy_edit(input, sizeof(input), ActionEdit);
    if (!input[0]) return;
    if (strncmp(input, "cp ", 3) == 0) strncpy(input, input + 3, 255);
    else if (strncmp(input, "mv ", 3) == 0) strncpy(input, input + 3, 255);
    else if (strncmp(input, "copy ", 5) == 0) strncpy(input, input + 5, 255);
    else if (strncmp(input, "ren ", 4) == 0) strncpy(input, input + 4, 255);

    char arg1[256], arg2[256]; split_args(input, arg1, arg2, sizeof(arg1));
    if (!arg2[0]) { if (!g_sel_name[0]) return; strncpy(arg2, arg1, 255); strncpy(arg1, g_sel_name, 255); }
    if (!arg1[0] || !arg2[0]) return;

    char cur[256], f1[256], f2[256]; copy_edit(cur, sizeof(cur), PathEdit);
    resolve_path(f1, sizeof(f1), cur, arg1);
    size_t l2 = strlen(arg2);
    if (l2 > 0 && is_sep(arg2[l2 - 1])) { char base[256]; resolve_path(base, sizeof(base), cur, arg2); path_join(f2, sizeof(f2), base, leaf_of(arg1)); }
    else { resolve_path(f2, sizeof(f2), cur, arg2); }

    const char* orig = f1; if (orig[0] && orig[1] == ':') orig += 2; while (*orig == '/') orig++;
    const char* dest = f2; if (dest[0] && dest[1] == ':') dest += 2; while (*dest == '/') dest++;
    if (strcmp(orig, dest) == 0) { GUI_Edit_SetText(ActionEdit, ""); return; }

    int res; fs_root();
    if (is_rename) {
        res = sys_fat_rename(orig, dest);
        if (res != 0 && fs_parent_of(orig)) res = sys_fat_rename(leaf_of(orig), leaf_of(dest));
        if (res != 0) { fs_root(); if (sys_fat_copy(orig, dest) == 0) { if (sys_fat_rm(orig) == 0) res = 0; } }
    } else { res = sys_fat_copy(orig, dest); }
    fs_root(); Carregar_Diretorio(cur); if (res == 0) GUI_Edit_SetText(ActionEdit, "");
}
static void OnRename(void* s) { (void)s; Op_CopyOrRename(true); }
static void OnCopy(void* s) { (void)s; Op_CopyOrRename(false); }

static void Preview_Clear(const char* motivo) {
    if (!PreviewBox) return;
    GUI_Image_Clear(PreviewBox); Label_SetText(LblPreview, motivo ? motivo : "Preview: (nenhum)"); g_preview_on = false;
}

static void Preview_Try(const char* nome) {
    if (!PreviewBox || !ends_ci(nome, ".BMP")) { Preview_Clear("Preview: nao e BMP"); return; }
    char cur[256], full[256]; copy_edit(cur, sizeof(cur), PathEdit); resolve_path(full, sizeof(full), cur, nome);
    if (GUI_Image_SetFromFile(PreviewBox, full) == 0) {
        char cap[256]; strcpy(cap, "Preview: "); strcat(cap, nome); Label_SetText(LblPreview, cap); g_preview_on = true;
    } else { Preview_Clear("Preview: erro ao abrir"); }
}

static void Apply_Selection(int idx, bool allow_open) {
    if (!FileList) return;
    if (idx < 0 || idx >= GUI_ListView_GetCount(FileList)) { Clear_Selection(); return; }
    char nome[64]; uint32_t tam = 0; uint8_t attr = 0;
    GUI_ListView_GetItem(FileList, idx, nome, &tam, &attr);
    strncpy(g_sel_name, nome, 63); g_sel_name[63] = '\0'; g_sel_attr = attr;

    bool dbl = allow_open && idx == g_last_idx && (g_now_tick - g_last_tick) >= 0 && (g_now_tick - g_last_tick) <= DBLCLICK_TICKS;
    g_last_idx = idx; g_last_tick = g_now_tick;

    if (attr & ATTR_DIR) {
        GUI_Edit_SetText(ActionEdit, nome); Preview_Clear("Preview: pasta");
        if (dbl) { if (strcmp(nome, "..") == 0) Go_Up(); else { char novo[256]; path_join(novo, sizeof(novo), edit_text(PathEdit), nome); Carregar_Diretorio(novo); } }
        return;
    }
    GUI_Edit_SetText(ActionEdit, nome);
    if (ends_ci(nome, ".ELF")) GUI_Edit_SetText(ExecEdit, nome);
    Preview_Try(nome);
    if (dbl && ends_ci(nome, ".ELF")) Op_Exec();
}

static void OnListClick(void* sender, int index) { (void)sender; Apply_Selection(index, true); }

static void Open_Selected(void) {
    if (!g_sel_name[0]) return;
    if (g_sel_attr & ATTR_DIR) { if (strcmp(g_sel_name, "..") == 0) Go_Up(); else { char novo[256]; path_join(novo, sizeof(novo), edit_text(PathEdit), g_sel_name); Carregar_Diretorio(novo); } return; }
    if (ends_ci(g_sel_name, ".ELF")) { GUI_Edit_SetText(ExecEdit, g_sel_name); Op_Exec(); }
}

static void List_Move(int delta) {
    if (!FileList) return;
    int count = GUI_ListView_GetCount(FileList); if (count <= 0) return;
    int idx = FileList->LVItemIndex; if (idx < 0) idx = (delta > 0) ? 0 : count - 1; else idx += delta;
    GUI_ListView_SetIndex(FileList, idx); Apply_Selection(FileList->LVItemIndex, false);
}

static bool Handle_App_Key(char key) {
    if (key == 0) return false;
    unsigned char ukey = (unsigned char)key;
    if (ukey == KEY_F5) { Carregar_Diretorio(edit_text(PathEdit)); return true; }
    if (key == '\n' || key == '\r') {
        if (MyApp.ActiveFocus == PathEdit) { Carregar_Diretorio(edit_text(PathEdit)); return true; }
        if (MyApp.ActiveFocus == FilterEdit) { Carregar_Diretorio(edit_text(PathEdit)); return true; }
        if (MyApp.ActiveFocus == ExecEdit) { Op_Exec(); return true; }
        if (MyApp.ActiveFocus == ActionEdit) { Op_NewDir(); return true; }
        if (MyApp.ActiveFocus == FileList) { Open_Selected(); return true; }
    }
    if (MyApp.ActiveFocus == FileList) {
        if (ukey == KEY_UP) { List_Move(-1); return true; }
        if (ukey == KEY_DOWN) { List_Move(+1); return true; }
        if (ukey == KEY_DEL) { Op_Delete(); return true; }
        if (key == '\b') { Go_Up(); return true; }
    }
    if (ukey == 27 && g_preview_on) { Preview_Clear("Preview: (fechado)"); return true; }
    return false;
}

typedef struct { uint8_t dummy[sizeof(IPC_WINDOW_LIST[0])]; volatile uint8_t fila_teclado_virtual; volatile uint8_t tem_evento_teclado; } __attribute__((packed)) AppWindowInfoExtended;

static char Obter_Tecla_Entrada(void) {
    if (my_app_slot < 0) return 0;
    AppWindowInfoExtended* ext = (AppWindowInfoExtended*)&IPC_WINDOW_LIST[my_app_slot];
    if (ext->tem_evento_teclado == 1) { char key = (char)ext->fila_teclado_virtual; ext->tem_evento_teclado = 0; return key; }
    return get_key();
}

static void Flush_Grafico_Janela(void) {
    if (my_app_slot < 0 || !MyApp.MainWindow) return;
    gui_draw_form((TForm*)MyApp.MainWindow); gui_render_form((TForm*)MyApp.MainWindow);
    OS_IPC_FlipBuffers(my_app_slot, WIN_W, WIN_H);
}

static void Tratar_Fechamento_Software(void) {
    if (my_app_slot < 0) return;
    if (MyApp.MainWindow) gui_set_prop(MyApp.MainWindow, PROP_VISIBLE, 0);
    uint32_t* b0 = (uint32_t*)(uintptr_t)IPC_WINDOW_LIST[my_app_slot].buffer_ptr_0;
    uint32_t* b1 = (uint32_t*)(uintptr_t)IPC_WINDOW_LIST[my_app_slot].buffer_ptr_1;
    if (b0) memset(b0, 0, WIN_W * WIN_H * 4); if (b1) memset(b1, 0, WIN_W * WIN_H * 4);
    IPC_WINDOW_LIST[my_app_slot].is_active = 0; sys_sleep(50);
}

static void Button_Press(TGUIControl* b) { if (b && b->KernelHandle) gui_set_prop((void*)b->KernelHandle, PROP_STATE, 2); }
static void Buttons_Release(void) {
    TGUIControl* btns[] = { GoButton, BtnRefresh, BtnUp, BtnNewDir, BtnRename, BtnCopy, BtnDel, BtnExecutar };
    for (size_t i = 0; i < sizeof(btns)/sizeof(btns[0]); i++) if (btns[i] && btns[i]->KernelHandle) gui_set_prop((void*)btns[i]->KernelHandle, PROP_STATE, 0);
}

/* [NOVO v1.6] O ponto caiu num Edit ou Memo? Esses precisam de TODO evento
   para o arrasto de selecao funcionar. Botoes usam debounce. */
static bool Clique_Em_Texto(int rx, int ry) {
    TGUIControl* alvos[] = { PathEdit, FilterEdit, ActionEdit, ExecEdit, DebugMemo };
    for (size_t i = 0; i < sizeof(alvos)/sizeof(alvos[0]); i++) {
        TGUIControl* c = alvos[i];
        if (c && rx >= c->Left && rx < c->Left + c->Width &&
                 ry >= c->Top  && ry < c->Top  + c->Height) return true;
    }
    return false;
}

int main(int argc, char* argv[]) {
    (void)argc; (void)argv;
    static int ultimo_x = 0, ultimo_y = 0, mouse_hold_timer = 0;
    static int quiet_frames = MOUSE_QUIET_RELEASE;
    static bool mouse_solto = true;
    bool primeiro_desenho = true, ultimo_estado_foco = false;

    graphics_init_app(WIN_W, WIN_H); wm_init();
    my_app_slot = OS_IPC_RegisterApp("Gerenciador de Arquivos v1.6", WIN_W, WIN_H);
    if (my_app_slot == -1) return -1;
    graphics_set_slot(my_app_slot);
    GUI_InitApplication(&MyApp, my_app_slot, "Gerenciador de Arquivos v1.6", WIN_W, WIN_H);
    if (MyApp.MainWindow) gui_set_prop(MyApp.MainWindow, PROP_COLOR, 0xC0C0C0);

    GUI_CreateLabel(&MyApp, 10, 42, "Caminho:");
    PathEdit = GUI_CreateEdit(&MyApp, 75, 38, 200, 25, "C:/", NULL);
    GUI_CreateLabel(&MyApp, 283, 42, "Filtro:");
    FilterEdit = GUI_CreateEdit(&MyApp, 330, 38, 90, 25, "", NULL);
    GoButton = GUI_CreateButton(&MyApp, 428, 38, 78, 25, "Navegar", OnGo);
    BtnRefresh = GUI_CreateButton(&MyApp, 512, 38, 62, 25, "Reler", OnRefresh);
    BtnUp = GUI_CreateButton(&MyApp, 580, 38, 62, 25, "Subir", OnUp);

    FileList = GUI_CreateListViewEx(&MyApp, 10, 75, 440, 250, OnListClick);

    GUI_CreateLabel(&MyApp, 462, 75, "Preview BMP:");
    PreviewBox = GUI_CreateImage(&MyApp, 462, 92, 286, 210, NULL);
    LblPreview = GUI_CreateLabel(&MyApp, 462, 308, "Preview: (nenhum)");

    GUI_CreateLabel(&MyApp, 10, 340, "Acao:");
    ActionEdit = GUI_CreateEdit(&MyApp, 60, 336, 688, 25, "", NULL);
    BtnNewDir = GUI_CreateButton(&MyApp, 10, 368, 165, 26, "Nova Pasta", OnNewDir);
    BtnRename = GUI_CreateButton(&MyApp, 185, 368, 165, 26, "Renomear", OnRename);
    BtnCopy = GUI_CreateButton(&MyApp, 360, 368, 165, 26, "Copiar", OnCopy);
    BtnDel = GUI_CreateButton(&MyApp, 535, 368, 213, 26, "Deletar", OnDelete);

    GUI_CreateLabel(&MyApp, 10, 406, "Executar:");
    ExecEdit = GUI_CreateEdit(&MyApp, 85, 402, 535, 25, "", NULL);
    BtnExecutar = GUI_CreateButton(&MyApp, 628, 402, 120, 25, "Executar", OnExec);

    LabelStatus = GUI_CreateLabel(&MyApp, 10, 434, "0 itens | C:/");
    GUI_CreateLabel(&MyApp, 10, 452, "Log:");
    DebugMemo = GUI_CreateMemo(&MyApp, 10, 470, 738, 118);

    /* [FIX v1.6] Fundo branco: o kernel desenha texto preto */
    if (DebugMemo && DebugMemo->KernelHandle)
        gui_set_prop((void*)DebugMemo->KernelHandle, PROP_COLOR, 0xFFFFFF);

    MyApp.ActiveFocus = PathEdit;
    g_focused_control = (void*)PathEdit->KernelHandle;
    GUI_Edit_SetFocus(PathEdit);

    Carregar_Diretorio("C:/");
    Flush_Grafico_Janela();

    Log_Debug("LOG DE DEBUG:");
    Log_Debug("Gerenciador de Arquivos v1.6 iniciado.");
    Log_Debug("Edits: clique posiciona, arrastar seleciona, Ctrl C/X/V/A.");
    Flush_Grafico_Janela();

    while (1) {
        g_now_tick++;
        if (IPC_WINDOW_LIST[my_app_slot].is_active == 0) { Tratar_Fechamento_Software(); break; }
        bool redraw = false;
        if (primeiro_desenho) { primeiro_desenho = false; redraw = true; }

        bool focado = (IPC_CONTROL->active_focus_slot == my_app_slot);
        if (focado != ultimo_estado_foco) {
            ultimo_estado_foco = focado;
            if (MyApp.MainWindow) ((TForm*)MyApp.MainWindow)->ActiveFocus = focado;
            redraw = true;
        }

        if (focado) {
            char key = Obter_Tecla_Entrada();
            if (key != 0) { if (!Handle_App_Key(key)) GUI_ProcessKeyboard(&MyApp, key); redraw = true; }
        }

        /* ================================================================
           MOUSE — dois caminhos:
           - Edit/Memo: TODO evento passa (arrasto precisa disso)
           - Botao/Lista: debounce de 2 frames
           O release so acontece apos MOUSE_QUIET_RELEASE frames sem evento.
           ================================================================ */
        if (IPC_WINDOW_LIST[my_app_slot].has_click_event == 1) {
            IPC_WINDOW_LIST[my_app_slot].has_click_event = 0;
            quiet_frames = 0;
            mouse_solto = false;

            if (focado) {
                int rx = IPC_WINDOW_LIST[my_app_slot].local_click_x;
                int ry = IPC_WINDOW_LIST[my_app_slot].local_click_y;
                ultimo_x = rx; ultimo_y = ry;

                if (Clique_Em_Texto(rx, ry)) {
                    /* Sem timer: cada movimento alimenta o arrasto */
                    mouse_hold_timer = 0;
                    events_process_mouse(rx, ry, 1, 0);
                    if (GUI_ProcessMouseClick(&MyApp, rx, ry)) redraw = true;
                }
                else if (mouse_hold_timer == 0) {
                    mouse_hold_timer = 2;
                    TGUIControl* btns[] = { GoButton, BtnRefresh, BtnUp, BtnNewDir,
                                            BtnRename, BtnCopy, BtnDel, BtnExecutar };
                    for (size_t i = 0; i < sizeof(btns)/sizeof(btns[0]); i++) {
                        TGUIControl* b = btns[i];
                        if (b && rx >= b->Left && rx < b->Left + b->Width &&
                                 ry >= b->Top  && ry < b->Top  + b->Height) {
                            Button_Press(b); break;
                        }
                    }
                    events_process_mouse(rx, ry, 1, 0);
                    if (GUI_ProcessMouseClick(&MyApp, rx, ry)) redraw = true;
                }
            }
        } else {
            if (quiet_frames < MOUSE_QUIET_RELEASE) quiet_frames++;
        }

        if (mouse_hold_timer > 0) {
            mouse_hold_timer--;
            if (mouse_hold_timer == 0) { Buttons_Release(); redraw = true; }
        }

        /* Release real: alguns frames SEM evento nenhum.
           Antes era no timer, o que matava o arrasto a cada 2 frames. */
        if (quiet_frames >= MOUSE_QUIET_RELEASE && !mouse_solto) {
            events_process_mouse(ultimo_x, ultimo_y, 0, 0);
            GUI_MouseRelease(&MyApp);
            mouse_solto = true;
            redraw = true;
        }

        if (redraw) Flush_Grafico_Janela();
        sys_sleep(focado ? 16 : 32);
    }
    sys_exit(); return 0;
}
