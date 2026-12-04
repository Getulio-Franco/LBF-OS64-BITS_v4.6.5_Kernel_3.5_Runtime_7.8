/* ============================================================================
   LBF SCANDISK v3.5 - Exame logico do FAT32 e do Runtime_Banco
   
   CORRECAO DE PERFORMANCE DA v3.5 (o lag nao era o desenho)
   
   A v3.3/v3.4 travava o mouse do sistema durante a LEITURA. Duas causas:
   
   (1) Read_File fazia stat + sys_fat_read do arquivo INTEIRO a cada
       chamada. O teste de determinismo chamava 2x por janela de 4 KB,
       mais 6x nas fatias. Um .ELF de 150 KB gerava ~80 leituras completas
       = 12 MB de I/O POR ARQUIVO. Com 15 arquivos, ~180 MB.
       Agora: CACHE por arquivo. Carrega uma vez, serve as fatias da RAM.
       O determinismo passou a usar 2 leituras diretas, nao por janela.
   
   (2) O exame rodava BLOQUEANTE dentro do callback do botao. O while(1)
       ficava parado: sem sys_sleep, sem processar mouse, sem redraw.
       Agora: maquina de estados em passos. Cada passo do loop principal
       processa UM arquivo, redesenha e dorme 16ms. A barra anda de verdade
       e o Explorer respira entre passos.
   
   HISTORICO DO BUG DO read_at (resolvido no kernel)
   O stub do int 0x80 lia arg4 de RCX (offset 96) mas o _do_syscall poe
   a4 em R10 (offset 40). Toda syscall de 4 argumentos recebia size no
   lugar do offset. Corrigido em interrupts.asm:
       mov r8, [rsp + 40]   ; arg4 <- R10
   Alem disso o driver retornava FS_SUCCESS com leitura parcial.
   Ambos corrigidos; a fase DRIVER agora serve de teste de regressao.
   
   CONVENCAO: sys_fat_read_at devolve 0 em sucesso (FS_SUCCESS), ou bytes
   lidos em kernels variantes. Aceitamos as duas. Clamp sempre aplicado.
   
   LIMITACAO
   Nao ve a FAT bruta: cluster orfao e cross-link exigiriam
   SYS_FATINFO/SYS_FATMAP no kernel. O exame aqui e LOGICO.
============================================================================ */

#include "Runtime_sdk/sdk/libgui.h"
#include "../system/graphics.h"
#include "../gui/wm.h"
#include "../system/string.h"
#include "../system/liblib.h"
#include "../system/sysutils.h"
#include "Runtime_sdk/components/TOS_IPC.h"

void gui_draw_form(TForm* form);
void gui_render_form(TForm* form);
extern void events_process_mouse(int x, int y, int pressed, int button);
extern void* g_focused_control;

/* ============================================================================
   [1] CONFIGURACAO
============================================================================ */

#define APP_TITLE   "LBF ScanDisk v3.5"

#define WIN_W       900
#define WIN_H       640

#define MAX_ITENS   256
#define NAME_CAP    48
#define PATH_CAP    128
#define MSG_LEN     224

#define CHUNK       4096u
#define MAX_DIRS    64

#define BTN_W(c)    ((int)(sizeof(c) - 1) * 10 + 15)

#define CLICK_COOLDOWN 8
#define CLICK_QUIET    3

#define K_ESC   27
#define K_F5    133

/* Layout */
#define FY_DIR_LBL   40
#define FY_DIR       58
#define FY_ACT1      92
#define FY_ACT2      124
#define FY_BAR_LBL   160
#define FY_BAR       178
#define FY_LOG_LBL   206
#define FY_LOG       224
#define FY_STAT      606

#define COR_JANELA  0xC0C0C0
#define COR_BRANCO  0xFFFFFF
#define COR_BAR_FUN 0xE0E0E0
#define COR_BAR_OK  0x2E8B57
#define COR_BAR_ERR 0xB03030
#define COR_BAR_WRN 0xD08000
#define COR_BAR_RUN 0x2D6CDF
#define COR_BORDA   0x808080

int my_app_slot = -1;
TGUIEnvironment MyApp;

/* --- Componentes --- */
static TGUIControl* EditDir     = NULL;
static TGUIControl* BtnIr       = NULL;
static TGUIControl* BtnSubir    = NULL;
static TGUIControl* BtnRaiz     = NULL;
static TGUIControl* ComboEscopo = NULL;

static TGUIControl* BtnInv      = NULL;
static TGUIControl* BtnLeit     = NULL;
static TGUIControl* BtnBancos   = NULL;
static TGUIControl* BtnOrfaos   = NULL;
static TGUIControl* BtnDriver   = NULL;
static TGUIControl* BtnEscr     = NULL;
static TGUIControl* BtnConfirmar= NULL;
static TGUIControl* BtnTudo     = NULL;
static TGUIControl* BtnLimpar   = NULL;
static TGUIControl* BtnExportar = NULL;

static TGUIControl* MemoLog     = NULL;
static TGUIControl* LblCount    = NULL;
static TGUIControl* LblStatus   = NULL;

/* ============================================================================
   [2] ESTADO
============================================================================ */

typedef struct {
    char     nome[NAME_CAP];
    uint32_t size;
    uint8_t  attr;
} Item;

static Item     g_itens[MAX_ITENS];
static int      g_nitens = 0;

static char     g_cwd[PATH_CAP] = "/";

static int g_alertas = 0, g_falhas = 0, g_oks = 0;
static int g_n_arq = 0, g_n_dir = 0;
static uint32_t g_bytes_total = 0;

static int  g_escopo = 0;
static bool escrita_armada = false;

static int  g_readat_conv = 0;
static bool g_readat_cache_only = false;
static int  g_readat_divergentes = 0;

/* --- Progresso --- */
static bool prog_ativo = false;
static bool prog_ja_rodou = false;
static int  prog_total = 1;
static int  prog_feito = 0;
static int  prog_erros = 0;
static char prog_label[64] = "";
static bool prog_fase_ok = true;

static bool prog_global_ok = true;
static bool prog_global_warn = false;
static bool prog_usar_global = false;

/* --- Buffers --- */
static uint8_t g_b1[CHUNK];
static uint8_t g_b2[CHUNK];
static uint8_t g_tmp[CHUNK];

/* --- Cache de arquivo (evita reler o inteiro a cada fatia) --- */
static char     g_cache_nome[NAME_CAP] = "";
static uint32_t g_cache_size = 0;
static bool     g_cache_valido = false;

/* --- Maquina de estados do exame --- */
typedef enum {
    JOB_IDLE = 0,
    JOB_INVENTARIO,
    JOB_LEITURA,
    JOB_BANCOS,
    JOB_ORFAOS,
    JOB_DRIVER,
    JOB_ESCRITA,
    JOB_RESUMO
} JobFase;

static JobFase g_job = JOB_IDLE;
static int  g_job_idx = 0;          /* proximo item a processar */
static bool g_job_completo = false; /* ESCANEAR TUDO: encadeia as fases */
static bool g_job_recursivo = false;
static char g_job_base[PATH_CAP] = "/";
static char g_job_dirs[MAX_DIRS][NAME_CAP];
static int  g_job_ndirs = 0;
static int  g_job_dir_atual = -1;   /* -1 = base, >=0 = subpasta */
static int  g_escrita_pass = 0;

static char status_msg[MSG_LEN] = "Pronto.";

static void Flush_Grafico_Janela(void);
static void Set_Status(const char* m);
static void log_line(const char* m);
static void Atualizar_Contadores(void);
static void Cache_Invalidar(void);

/* ============================================================================
   [3] HELPERS DE TEXTO
============================================================================ */

static void s_copy(char* out, size_t n, const char* in) {
    if (!out || n == 0) return;
    if (!in) in = "";
    strncpy(out, in, n - 1);
    out[n - 1] = '\0';
}

static void s_cat(char* out, size_t n, const char* in) {
    if (!out || n == 0 || !in) return;
    size_t used = strlen(out);
    if (used >= n - 1) return;
    strncat(out, in, n - used - 1);
    out[n - 1] = '\0';
}

static void num_cat(char* out, size_t n, uint32_t v) {
    char b[16];
    itoa((uint64_t)v, b, 10);
    s_cat(out, n, b);
}

static void Label_SetText(TGUIControl* lbl, const char* text) {
    if (!lbl || !lbl->KernelHandle || !text) return;
    gui_set_prop((void*)lbl->KernelHandle, PROP_CAPTION, (uintptr_t)text);
}

static const char* edit_text(TGUIControl* e) {
    const char* t = e ? GUI_Edit_GetText(e) : NULL;
    return t ? t : "";
}

static void Set_Status(const char* m) {
    s_copy(status_msg, sizeof(status_msg), m);
    Label_SetText(LblStatus, status_msg);
}

static int dentro(TGUIControl* c, int x, int y) {
    return c && x >= c->Left && x < (c->Left + c->Width) &&
                y >= c->Top  && y < (c->Top + c->Height);
}

static bool Clique_Em_Texto(int rx, int ry) {
    return dentro(EditDir, rx, ry) || dentro(MemoLog, rx, ry);
}

static bool Combo_Aberto(void) {
    return ComboEscopo && ComboEscopo->DroppedDown;
}

static void format_bytes(char* out, size_t n, uint32_t b) {
    out[0] = '\0';
    if (b >= 1048576u) { num_cat(out, n, b / 1048576u); s_cat(out, n, " MB"); }
    else if (b >= 1024u) { num_cat(out, n, b / 1024u); s_cat(out, n, " KB"); }
    else { num_cat(out, n, b); s_cat(out, n, " B"); }
}

static bool ends_with(const char* s, const char* suf) {
    int L = (int)strlen(s), F = (int)strlen(suf);
    if (F > L) return false;
    return strcmp(s + L - F, suf) == 0;
}

/* ============================================================================
   [4] LOG
============================================================================ */

static void log_line(const char* m) {
    char buf[512];
    s_copy(buf, sizeof(buf), m);
    s_cat(buf, sizeof(buf), "\n");
    if (MemoLog) GUI_Memo_AddStr(MemoLog, buf);
}

static void log_ok(const char* m)     { g_oks++;     log_line(m); }
static void log_alerta(const char* m) { g_alertas++; log_line(m); }
static void log_falha(const char* m)  { g_falhas++;  log_line(m); }

static void log_clear(void) {
    if (MemoLog) GUI_Memo_Clear(MemoLog);
}

/* ============================================================================
   [5] PROGRESSO
   
   Sem flush dentro das funcoes: quem desenha e o loop principal, uma vez
   por passo. Assim a barra anda e o mouse tem tempo entre passos.
============================================================================ */

#define BAR_X 12
#define BAR_Y FY_BAR
#define BAR_W (WIN_W - 24)
#define BAR_H 18

static void Prog_Iniciar(const char* label, int total) {
    prog_ativo = true;
    prog_ja_rodou = true;
    prog_total = total > 0 ? total : 1;
    prog_feito = 0;
    prog_erros = 0;
    prog_fase_ok = true;
    prog_usar_global = false;
    s_copy(prog_label, sizeof(prog_label), label);
}

static void Prog_Avanca(bool ok) {
    prog_feito++;
    if (!ok) { prog_erros++; prog_fase_ok = false; }
}

static void Prog_Fim(void) {
    prog_ativo = false;
    if (prog_feito == 0) prog_fase_ok = true;
    Atualizar_Contadores();
}

static void Prog_Veredito_Global(bool ok, bool warn, const char* label) {
    prog_ativo = false;
    prog_ja_rodou = true;
    prog_global_ok = ok;
    prog_global_warn = warn;
    prog_usar_global = true;
    prog_total = 1;
    prog_feito = 1;
    s_copy(prog_label, sizeof(prog_label), label);
}

static void Desenhar_Progresso(void) {
    sys_draw_rect(BAR_X, BAR_Y, BAR_W, BAR_H, COR_BAR_FUN);

    if (!prog_ja_rodou) {
        sys_draw_string(BAR_X + 8, BAR_Y + 5, "aguardando exame", 0x606060, 1);
        return;
    }

    int util = BAR_W - 2;
    if (prog_total <= 0) prog_total = 1;
    int w = (int)((uint64_t)util * (uint64_t)prog_feito / (uint64_t)prog_total);
    if (w < 0) w = 0;
    if (w > util) w = util;

    uint32_t cor;
    if (prog_ativo)            cor = COR_BAR_RUN;
    else if (prog_usar_global) cor = prog_global_ok ? (prog_global_warn ? COR_BAR_WRN : COR_BAR_OK)
                                                    : COR_BAR_ERR;
    else                       cor = prog_fase_ok ? COR_BAR_OK : COR_BAR_ERR;

    if (w > 0) sys_draw_rect(BAR_X + 1, BAR_Y + 1, w, BAR_H - 2, cor);

    char txt[96];
    s_copy(txt, sizeof(txt), prog_label);
    if (!prog_usar_global && prog_total > 1) {
        s_cat(txt, sizeof(txt), "  ");
        num_cat(txt, sizeof(txt), (uint32_t)prog_feito);
        s_cat(txt, sizeof(txt), "/");
        num_cat(txt, sizeof(txt), (uint32_t)prog_total);
    }
    int tw = (int)strlen(txt) * 8;
    int tx = BAR_X + (BAR_W - tw) / 2;
    if (tx < BAR_X + 4) tx = BAR_X + 4;
    uint32_t cor_txt = (w > BAR_W / 2) ? 0xFFFFFF : 0x000000;
    sys_draw_string(tx, BAR_Y + 5, txt, cor_txt, 1);
}

/* ============================================================================
   [6] CONTADORES
============================================================================ */

static void Atualizar_Contadores(void) {
    char buf[160], sz[24];
    buf[0] = '\0';
    num_cat(buf, sizeof(buf), (uint32_t)g_n_arq);
    s_cat(buf, sizeof(buf), " arq  ");
    num_cat(buf, sizeof(buf), (uint32_t)g_n_dir);
    s_cat(buf, sizeof(buf), " dir  ");
    format_bytes(sz, sizeof(sz), g_bytes_total);
    s_cat(buf, sizeof(buf), sz);
    s_cat(buf, sizeof(buf), "  |  ok ");
    num_cat(buf, sizeof(buf), (uint32_t)g_oks);
    s_cat(buf, sizeof(buf), "  alertas ");
    num_cat(buf, sizeof(buf), (uint32_t)g_alertas);
    s_cat(buf, sizeof(buf), "  falhas ");
    num_cat(buf, sizeof(buf), (uint32_t)g_falhas);
    Label_SetText(LblCount, buf);
}

static void Reset_Contadores(void) {
    g_alertas = 0; g_falhas = 0; g_oks = 0;
    g_n_arq = 0; g_n_dir = 0; g_bytes_total = 0;
    Atualizar_Contadores();
}

/* ============================================================================
   [7] IPC / JANELA
============================================================================ */

typedef struct {
    uint8_t dummy[sizeof(IPC_WINDOW_LIST[0])];
    volatile uint8_t fila_teclado_virtual;
    volatile uint8_t tem_evento_teclado;
} __attribute__((packed)) AppWindowInfoExtended;

static char Obter_Tecla_Entrada(void) {
    if (my_app_slot < 0) return 0;
    AppWindowInfoExtended* ext = (AppWindowInfoExtended*)&IPC_WINDOW_LIST[my_app_slot];
    if (ext->tem_evento_teclado == 1) {
        char key = (char)ext->fila_teclado_virtual;
        ext->tem_evento_teclado = 0;
        return key;
    }
    return get_key();
}

static void Flush_Grafico_Janela(void) {
    if (my_app_slot < 0 || !MyApp.MainWindow) return;
    gui_draw_form((TForm*)MyApp.MainWindow);
    gui_render_form((TForm*)MyApp.MainWindow);
    Desenhar_Progresso();
    OS_IPC_FlipBuffers(my_app_slot, WIN_W, WIN_H);
}

static void Tratar_Fechamento_Software(void) {
    if (my_app_slot < 0) return;
    if (MyApp.MainWindow) gui_set_prop(MyApp.MainWindow, PROP_VISIBLE, 0);
    uint32_t* b0 = (uint32_t*)(uintptr_t)IPC_WINDOW_LIST[my_app_slot].buffer_ptr_0;
    uint32_t* b1 = (uint32_t*)(uintptr_t)IPC_WINDOW_LIST[my_app_slot].buffer_ptr_1;
    if (b0) memset(b0, 0, WIN_W * WIN_H * 4);
    if (b1) memset(b1, 0, WIN_W * WIN_H * 4);
    IPC_WINDOW_LIST[my_app_slot].is_active = 0;
    sys_sleep(50);
}

/* ============================================================================
   [8] FILESYSTEM
============================================================================ */

static int fs_root(void) {
    int r = sys_fat_chdir("/");
    if (r != 0) r = sys_fat_chdir("0:/");
    return r;
}

static bool Ir_Para(const char* path) {
    if (!path || !path[0]) return false;
    if (fs_root() != 0) return false;

    const char* p = path;
    if (p[0] && p[1] == ':') p += 2;
    while (*p == '/' || *p == '\\') p++;
    if (!*p) return true;

    char comp[NAME_CAP];
    while (*p) {
        int i = 0;
        while (*p && *p != '/' && *p != '\\' && i < NAME_CAP - 1) comp[i++] = *p++;
        comp[i] = '\0';
        while (*p == '/' || *p == '\\') p++;
        if (!comp[0] || strcmp(comp, ".") == 0) continue;
        if (strcmp(comp, "..") == 0) { fs_root(); continue; }
        if (sys_fat_chdir(comp) != 0) { fs_root(); return false; }
    }
    return true;
}

static void Voltar_Cwd(void) {
    if (!Ir_Para(g_cwd)) fs_root();
}

/* ============================================================================
   [8b] CACHE + LEITURA
   
   [FIX CENTRAL] Antes cada Read_File relia o arquivo inteiro. Agora o
   arquivo pequeno e carregado uma vez em g_tmp e as fatias saem da RAM.
============================================================================ */

static void Cache_Invalidar(void) {
    g_cache_nome[0] = '\0';
    g_cache_size = 0;
    g_cache_valido = false;
}

static bool Cache_Garantir(const char* name) {
    if (g_cache_valido && strcmp(g_cache_nome, name) == 0) return true;

    Cache_Invalidar();

    file_info_t fi;
    if (sys_fat_stat((char*)name, &fi) != 0) return false;
    if (fi.size == 0 || fi.size > CHUNK) return false;

    memset(g_tmp, 0, sizeof(g_tmp));
    int n = sys_fat_read((char*)name, g_tmp, fi.size);
    if (n != (int)fi.size) return false;

    s_copy(g_cache_nome, NAME_CAP, name);
    g_cache_size = fi.size;
    g_cache_valido = true;
    return true;
}

static bool Read_File(const char* name, uint8_t* buf, uint32_t len, uint32_t off) {
    if (len == 0) return true;

    /* caminho rapido: arquivo pequeno ja em cache */
    if (Cache_Garantir(name)) {
        if (off >= g_cache_size) return false;
        if (off + len > g_cache_size) len = g_cache_size - off;
        memcpy(buf, g_tmp + off, len);
        return true;
    }

    /* arquivo grande: read_at direto (agora corrigido no kernel) */
    file_info_t fi;
    if (sys_fat_stat((char*)name, &fi) != 0) return false;
    if (off >= fi.size) return false;
    if (off + len > fi.size) len = fi.size - off;
    if (len == 0) return true;

    memset(buf, 0, len);
    int n = sys_fat_read_at(name, buf, len, off);
    return (n == 0 || n == (int)len);
}

static bool Read_At_Raw(const char* name, uint8_t* buf, uint32_t len, uint32_t off) {
    if (len == 0) return true;
    int n = sys_fat_read_at(name, buf, len, off);
    return (n == 0 || n == (int)len);
}

/* ============================================================================
   [9] COLETA DE ITENS
============================================================================ */

static void Coletar_Itens(void) {
    Cache_Invalidar();
    g_nitens = 0;
    int idx = 0;
    while (idx < 2048 && g_nitens < MAX_ITENS) {
        char nome[64]; file_info_t fi;
        memset(nome, 0, sizeof(nome));
        memset(&fi, 0, sizeof(fi));
        if (sys_fat_readdir(idx, nome, &fi) != 1) break;
        idx++;
        if (!nome[0] || strcmp(nome, ".") == 0 || strcmp(nome, "..") == 0) continue;

        for (int k = 0; k < g_nitens; k++) {
            if (strcmp(g_itens[k].nome, nome) == 0) {
                char m[MSG_LEN];
                s_copy(m, sizeof(m), "  ALERTA nome duplicado: ");
                s_cat(m, sizeof(m), nome);
                log_alerta(m);
            }
        }

        Item* it = &g_itens[g_nitens++];
        s_copy(it->nome, NAME_CAP, nome);
        it->size = fi.size;
        it->attr = fi.attributes;
    }
}

/* Um item do inventario: chamado em passos pelo job */
static bool Passo_Inventario(int i) {
    if (i < 0 || i >= g_nitens) return true;

    Item* it = &g_itens[i];
    bool dir = (it->attr & 0x10) != 0;

    if (dir) g_n_dir++;
    else { g_n_arq++; g_bytes_total += it->size; }

    char line[MSG_LEN], sz[24];
    s_copy(line, sizeof(line), dir ? "  [DIR] " : "  [ARQ] ");
    s_cat(line, sizeof(line), it->nome);
    if (!dir) {
        s_cat(line, sizeof(line), "  ");
        format_bytes(sz, sizeof(sz), it->size);
        s_cat(line, sizeof(line), sz);
        if (it->size == 0) s_cat(line, sizeof(line), " (vazio)");
    }

    bool ok = true;
    if (!dir && (it->attr & 0x0E)) {
        s_cat(line, sizeof(line), "  attr=0x");
        char hx[8];
        itoa((uint64_t)it->attr, hx, 16);
        s_cat(line, sizeof(line), hx);
        log_alerta(line);
        ok = false;
    } else {
        log_line(line);
    }
    return ok;
}

/* ============================================================================
   [10] TESTE DE LEITURA (um arquivo por passo)
   
   [FIX] Determinismo com 2 leituras DIRETAS, nao por janela via Read_File.
   Fatias read_at comparadas contra o buffer ja em memoria.
============================================================================ */

static bool Testar_Leitura_Arquivo(const char* nome, uint32_t size) {
    char m[MSG_LEN];
    if (size == 0) return true;

    Cache_Invalidar();

    if (size <= CHUNK) {
        memset(g_b1, 0, CHUNK);
        memset(g_b2, 0, CHUNK);

        int n1 = sys_fat_read((char*)nome, g_b1, size);
        int n2 = sys_fat_read((char*)nome, g_b2, size);

        if (n1 != (int)size || n2 != (int)size) {
            s_copy(m, sizeof(m), "  FALHA leitura de ");
            s_cat(m, sizeof(m), nome);
            log_falha(m);
            return false;
        }
        if (memcmp(g_b1, g_b2, size) != 0) {
            uint32_t d = 0;
            while (d < size && g_b1[d] == g_b2[d]) d++;
            s_copy(m, sizeof(m), "  FALHA leitura INSTAVEL em ");
            s_cat(m, sizeof(m), nome);
            s_cat(m, sizeof(m), " @");
            num_cat(m, sizeof(m), d);
            log_falha(m);
            return false;
        }

        /* fatias read_at com clamp, comparadas contra g_b1 */
        uint32_t pontos[3];
        pontos[0] = 0;
        pontos[1] = size / 2;
        pontos[2] = (size > 16) ? size - 16 : 0;

        for (int t = 0; t < 3; t++) {
            uint32_t o = pontos[t];
            if (o >= size) continue;
            uint32_t len = size - o;
            if (len > 16) len = 16;

            uint8_t fatia[16];
            memset(fatia, 0, sizeof(fatia));
            if (!Read_At_Raw(nome, fatia, len, o)) {
                s_copy(m, sizeof(m), "  FALHA fatia @");
                num_cat(m, sizeof(m), o);
                s_cat(m, sizeof(m), " em ");
                s_cat(m, sizeof(m), nome);
                log_falha(m);
                return false;
            }
            if (memcmp(fatia, g_b1 + o, len) != 0) {
                s_copy(m, sizeof(m), "  FALHA fatia diverge @");
                num_cat(m, sizeof(m), o);
                s_cat(m, sizeof(m), " em ");
                s_cat(m, sizeof(m), nome);
                log_falha(m);
                return false;
            }
        }

        s_copy(m, sizeof(m), "  ok leitura: ");
        s_cat(m, sizeof(m), nome);
        log_ok(m);
        return true;
    }

    /* arquivo grande: amostra 3 janelas em vez de varrer tudo */
    uint32_t pontos[3];
    pontos[0] = 0;
    pontos[1] = (size > CHUNK) ? (size / 2) : 0;
    pontos[2] = (size > CHUNK) ? (size - CHUNK) : 0;

    for (int t = 0; t < 3; t++) {
        uint32_t o = pontos[t];
        uint32_t len = size - o;
        if (len > CHUNK) len = CHUNK;

        memset(g_b1, 0, CHUNK);
        memset(g_b2, 0, CHUNK);

        if (!Read_At_Raw(nome, g_b1, len, o) || !Read_At_Raw(nome, g_b2, len, o)) {
            s_copy(m, sizeof(m), "  FALHA leitura @");
            num_cat(m, sizeof(m), o);
            s_cat(m, sizeof(m), " em ");
            s_cat(m, sizeof(m), nome);
            log_falha(m);
            return false;
        }
        if (memcmp(g_b1, g_b2, len) != 0) {
            s_copy(m, sizeof(m), "  FALHA instavel @");
            num_cat(m, sizeof(m), o);
            s_cat(m, sizeof(m), " em ");
            s_cat(m, sizeof(m), nome);
            log_falha(m);
            return false;
        }
    }

    s_copy(m, sizeof(m), "  ok leitura (amostrada): ");
    s_cat(m, sizeof(m), nome);
    log_ok(m);
    return true;
}

/* ============================================================================
   [11] INTEGRIDADE DO BANCO
============================================================================ */

static uint32_t Rd32(const uint8_t* b, uint32_t off) {
    uint32_t v = 0;
    memcpy(&v, b + off, 4);
    return v;
}

static void Testar_TBL(const char* nome, uint32_t size) {
    char m[MSG_LEN];

    if (size < 32) {
        s_copy(m, sizeof(m), "  FALHA ");
        s_cat(m, sizeof(m), nome);
        s_cat(m, sizeof(m), " menor que o header (32 B)");
        log_falha(m);
        return;
    }

    uint8_t hdr[32];
    memset(hdr, 0, sizeof(hdr));
    if (!Read_File(nome, hdr, 32, 0)) {
        s_copy(m, sizeof(m), "  FALHA leitura do header de ");
        s_cat(m, sizeof(m), nome);
        log_falha(m);
        return;
    }

    int bad = 0;
    const char* esp = "LBFTBL1";
    for (int i = 0; i < 7; i++) if (hdr[i] != (uint8_t)esp[i]) bad++;
    if (bad) {
        s_copy(m, sizeof(m), "  FALHA ");
        s_cat(m, sizeof(m), nome);
        s_cat(m, sizeof(m), " MAGIC corrompido em ");
        num_cat(m, sizeof(m), (uint32_t)bad);
        s_cat(m, sizeof(m), " byte(s) -> recover.elf FIX MAGIC");
        log_falha(m);
        return;
    }

    uint32_t ncam = Rd32(hdr, 12), nreg = Rd32(hdr, 16);
    uint32_t npk  = Rd32(hdr, 20), rsz  = Rd32(hdr, 24);

    uint32_t ndesc = 0, soma = 2;
    int pk_idx = -1;
    uint8_t pk_tam = 0;
    uint32_t pk_off = 0;
    bool pk_ai = false;

    for (uint32_t i = 0; i < 64; i++) {
        uint32_t d = 32 + i * 32;
        if (d + 32 > size) break;
        uint8_t desc[32];
        memset(desc, 0, sizeof(desc));
        if (!Read_File(nome, desc, 32, d)) break;
        if (desc[0] == 0x00 || desc[0] == 0xE5) break;
        uint8_t tipo = desc[16], tam = desc[17], flags = desc[18];
        if (tipo < 1 || tipo > 4 || tam < 1) break;
        if ((flags & 1) && pk_idx < 0) {
            pk_idx = (int)ndesc;
            pk_tam = tam;
            pk_off = soma;
            pk_ai = (flags & 2) != 0;
        }
        soma += tam;
        ndesc++;
    }

    uint32_t hdr_size = 32 + 32 * ndesc;
    uint32_t regs_calc = (size > hdr_size && soma > 0) ? (size - hdr_size) / soma : 0;

    int problemas = 0;

    if (ndesc == 0) {
        s_copy(m, sizeof(m), "  FALHA ");
        s_cat(m, sizeof(m), nome);
        s_cat(m, sizeof(m), " nenhum descritor valido -> recover.elf");
        log_falha(m);
        return;
    }
    if (ncam != ndesc) {
        s_copy(m, sizeof(m), "  FALHA ");
        s_cat(m, sizeof(m), nome);
        s_cat(m, sizeof(m), " num_campos=");
        num_cat(m, sizeof(m), ncam);
        s_cat(m, sizeof(m), " mas descritores=");
        num_cat(m, sizeof(m), ndesc);
        s_cat(m, sizeof(m), " -> FIX HEADER");
        log_falha(m);
        problemas++;
    }
    if (rsz != soma) {
        s_copy(m, sizeof(m), "  FALHA ");
        s_cat(m, sizeof(m), nome);
        s_cat(m, sizeof(m), " rec_size=");
        num_cat(m, sizeof(m), rsz);
        s_cat(m, sizeof(m), " mas soma dos campos=");
        num_cat(m, sizeof(m), soma);
        s_cat(m, sizeof(m), " -> FIX HEADER");
        log_falha(m);
        problemas++;
    }
    if (nreg != regs_calc) {
        s_copy(m, sizeof(m), "  ALERTA ");
        s_cat(m, sizeof(m), nome);
        s_cat(m, sizeof(m), " num_regs=");
        num_cat(m, sizeof(m), nreg);
        s_cat(m, sizeof(m), " capacidade calculada=");
        num_cat(m, sizeof(m), regs_calc);
        log_alerta(m);
        problemas++;
    }
    if (npk < regs_calc + 1) {
        s_copy(m, sizeof(m), "  ALERTA ");
        s_cat(m, sizeof(m), nome);
        s_cat(m, sizeof(m), " next_pk=");
        num_cat(m, sizeof(m), npk);
        s_cat(m, sizeof(m), " menor que regs+1 (PK pode repetir)");
        log_alerta(m);
        problemas++;
    }

    uint32_t vivos = 0, mortos = 0;
    int flag_ruim = 0, pk_dup = 0, pk_zero = 0;

    #define PK_SEEN 256
    static char pks[PK_SEEN][24];
    int n_pks = 0;

    uint32_t usar_rsz = (rsz >= 2 && rsz <= 4096) ? rsz : soma;

    for (uint32_t r = 0; r < regs_calc; r++) {
        uint32_t base = hdr_size + r * usar_rsz;
        if (base + usar_rsz > size) break;

        uint8_t flag = 0;
        if (!Read_File(nome, &flag, 1, base)) break;

        if (flag == 1) vivos++;
        else if (flag == 0) mortos++;
        else { flag_ruim++; continue; }

        if (flag != 1 || pk_idx < 0) continue;

        uint8_t pb[24];
        memset(pb, 0, sizeof(pb));
        uint32_t plen = pk_tam > 23 ? 23 : pk_tam;
        if (base + pk_off + plen > size) continue;
        if (!Read_File(nome, pb, plen, base + pk_off)) continue;

        char val[24];
        val[0] = '\0';
        if (pk_tam <= 4) {
            uint32_t v = 0;
            for (int b = 0; b < pk_tam; b++) v |= ((uint32_t)pb[b]) << (8 * b);
            num_cat(val, sizeof(val), v);
        } else {
            int k = 0;
            while (k < (int)plen && pb[k] != 0) k++;
            while (k > 0 && pb[k-1] == ' ') k--;
            for (int i = 0; i < k; i++) val[i] = (pb[i] >= 0x20) ? (char)pb[i] : '.';
            val[k] = '\0';
        }

        if (pk_ai && strcmp(val, "0") == 0) pk_zero++;

        bool dup = false;
        for (int i = 0; i < n_pks; i++)
            if (strcmp(pks[i], val) == 0) { dup = true; break; }
        if (dup) pk_dup++;
        else if (n_pks < PK_SEEN) { s_copy(pks[n_pks], sizeof(pks[0]), val); n_pks++; }
    }

    if (flag_ruim) {
        s_copy(m, sizeof(m), "  FALHA ");
        s_cat(m, sizeof(m), nome);
        s_cat(m, sizeof(m), " ");
        num_cat(m, sizeof(m), (uint32_t)flag_ruim);
        s_cat(m, sizeof(m), " registro(s) com flag invalida -> recover.elf");
        log_falha(m);
        problemas++;
    }
    if (pk_dup) {
        s_copy(m, sizeof(m), "  FALHA ");
        s_cat(m, sizeof(m), nome);
        s_cat(m, sizeof(m), " ");
        num_cat(m, sizeof(m), (uint32_t)pk_dup);
        s_cat(m, sizeof(m), " PK duplicada(s)");
        log_falha(m);
        problemas++;
    }
    if (pk_zero) {
        s_copy(m, sizeof(m), "  ALERTA ");
        s_cat(m, sizeof(m), nome);
        s_cat(m, sizeof(m), " ");
        num_cat(m, sizeof(m), (uint32_t)pk_zero);
        s_cat(m, sizeof(m), " PK autoincrement = 0");
        log_alerta(m);
        problemas++;
    }

    if (!problemas) {
        s_copy(m, sizeof(m), "  ok banco: ");
        s_cat(m, sizeof(m), nome);
        s_cat(m, sizeof(m), "  campos=");
        num_cat(m, sizeof(m), ndesc);
        s_cat(m, sizeof(m), " vivos=");
        num_cat(m, sizeof(m), vivos);
        s_cat(m, sizeof(m), " deletados=");
        num_cat(m, sizeof(m), mortos);
        log_ok(m);
    }
}

static void Testar_CAT(const char* nome, uint32_t size) {
    char m[MSG_LEN];

    if (size < 12) {
        s_copy(m, sizeof(m), "  FALHA ");
        s_cat(m, sizeof(m), nome);
        s_cat(m, sizeof(m), " menor que o header (12 B)");
        log_falha(m);
        return;
    }

    uint8_t hdr[12];
    memset(hdr, 0, sizeof(hdr));
    if (!Read_File(nome, hdr, 12, 0)) {
        s_copy(m, sizeof(m), "  FALHA leitura do header de ");
        s_cat(m, sizeof(m), nome);
        log_falha(m);
        return;
    }

    int bad = 0;
    const char* esp = "LBFCAT1";
    for (int i = 0; i < 7; i++) if (hdr[i] != (uint8_t)esp[i]) bad++;
    if (bad) {
        s_copy(m, sizeof(m), "  FALHA ");
        s_cat(m, sizeof(m), nome);
        s_cat(m, sizeof(m), " MAGIC corrompido em ");
        num_cat(m, sizeof(m), (uint32_t)bad);
        s_cat(m, sizeof(m), " byte(s) -> recover.elf FIX MAGIC");
        log_falha(m);
        return;
    }

    uint32_t ne = Rd32(hdr, 8);
    if (ne > 256) {
        s_copy(m, sizeof(m), "  ALERTA ");
        s_cat(m, sizeof(m), nome);
        s_cat(m, sizeof(m), " entradas=");
        num_cat(m, sizeof(m), ne);
        s_cat(m, sizeof(m), " (suspeito, acima de 256)");
        log_alerta(m);
        return;
    }

    s_copy(m, sizeof(m), "  ok catalogo: ");
    s_cat(m, sizeof(m), nome);
    s_cat(m, sizeof(m), "  entradas=");
    num_cat(m, sizeof(m), ne);
    log_ok(m);
}

/* ============================================================================
   [12] ORFAOS — analise local, sem I/O por item
============================================================================ */

static void Analisar_Orfaos(void) {
    log_line("--- ORFAOS E RESIDUOS ---");

    int n_cat = 0, n_tbl = 0, n_residuo = 0;
    char cats[32][8];
    int nc = 0;

    for (int i = 0; i < g_nitens && nc < 32; i++) {
        if (g_itens[i].attr & 0x10) continue;
        if (!ends_with(g_itens[i].nome, ".CAT")) continue;
        n_cat++;
        int L = (int)strlen(g_itens[i].nome) - 4;
        if (L > 7) L = 7;
        for (int k = 0; k < L; k++) cats[nc][k] = g_itens[i].nome[k];
        cats[nc][L] = '\0';
        nc++;
    }

    for (int i = 0; i < g_nitens; i++) {
        if (g_itens[i].attr & 0x10) continue;
        const char* n = g_itens[i].nome;

        if (ends_with(n, ".TBL")) {
            n_tbl++;
            char pref[5];
            s_copy(pref, sizeof(pref), n);
            pref[4] = '\0';

            bool tem_cat = false;
            for (int k = 0; k < nc; k++)
                if (strncmp(cats[k], pref, 4) == 0) { tem_cat = true; break; }

            if (!tem_cat) {
                char m[MSG_LEN];
                s_copy(m, sizeof(m), "  ALERTA tabela orfa: ");
                s_cat(m, sizeof(m), n);
                s_cat(m, sizeof(m), " sem .CAT com prefixo ");
                s_cat(m, sizeof(m), pref);
                log_alerta(m);
            }
        }

        bool residuo = ends_with(n, ".OLD") || ends_with(n, ".TMP") ||
                       ends_with(n, ".BAK") || ends_with(n, ".TST") ||
                       strncmp(n, "SCANTEST", 8) == 0;
        if (residuo) {
            n_residuo++;
            char m[MSG_LEN], sz[24];
            s_copy(m, sizeof(m), "  residuo: ");
            s_cat(m, sizeof(m), n);
            s_cat(m, sizeof(m), "  ");
            format_bytes(sz, sizeof(sz), g_itens[i].size);
            s_cat(m, sizeof(m), sz);
            log_line(m);
        }
    }

    for (int k = 0; k < nc; k++) {
        bool tem_tbl = false;
        for (int i = 0; i < g_nitens; i++) {
            if (g_itens[i].attr & 0x10) continue;
            if (!ends_with(g_itens[i].nome, ".TBL")) continue;
            if (strncmp(g_itens[i].nome, cats[k], 4) == 0) { tem_tbl = true; break; }
        }
        if (!tem_tbl) {
            char m[MSG_LEN];
            s_copy(m, sizeof(m), "  ALERTA catalogo sem tabela: ");
            s_cat(m, sizeof(m), cats[k]);
            s_cat(m, sizeof(m), ".CAT");
            log_alerta(m);
        }
    }

    char s[MSG_LEN];
    s_copy(s, sizeof(s), "  catalogos=");
    num_cat(s, sizeof(s), (uint32_t)n_cat);
    s_cat(s, sizeof(s), " tabelas=");
    num_cat(s, sizeof(s), (uint32_t)n_tbl);
    s_cat(s, sizeof(s), " residuos=");
    num_cat(s, sizeof(s), (uint32_t)n_residuo);
    log_line(s);

    if (n_residuo) {
        log_line("  Residuos .OLD/.BAK sao normais apos alter/backup.");
        log_line("  .TMP/.TST ou SCANTEST.* indicam operacao interrompida.");
    }
}

/* ============================================================================
   [13] DRIVER: read_at vs read (um arquivo por passo)
============================================================================ */

static bool Testar_Driver_Arquivo(const char* nome, uint32_t sz) {
    static uint8_t a[512], b[512];
    memset(a, 0, sizeof(a));
    memset(b, 0, sizeof(b));

    int n = sys_fat_read((char*)nome, a, sz);
    if (n != (int)sz) {
        char m[MSG_LEN];
        s_copy(m, sizeof(m), "  FALHA read inteiro em ");
        s_cat(m, sizeof(m), nome);
        log_falha(m);
        return false;
    }

    int nr = sys_fat_read_at(nome, b, sz, 0);

    char m[MSG_LEN];
    if (memcmp(a, b, sz) != 0) {
        int zeros = 0;
        for (uint32_t k = 0; k < sz; k++) if (b[k] == 0) zeros++;
        s_copy(m, sizeof(m), "  ALERTA ");
        s_cat(m, sizeof(m), nome);
        s_cat(m, sizeof(m), ": read_at difere (rc=");
        num_cat(m, sizeof(m), (uint32_t)(nr < 0 ? 0 : nr));
        s_cat(m, sizeof(m), ", ");
        num_cat(m, sizeof(m), (uint32_t)zeros);
        s_cat(m, sizeof(m), "/");
        num_cat(m, sizeof(m), sz);
        s_cat(m, sizeof(m), " bytes zero)");
        log_alerta(m);
        g_readat_divergentes++;
        return false;
    }

    s_copy(m, sizeof(m), "  ok ");
    s_cat(m, sizeof(m), nome);
    s_cat(m, sizeof(m), ": read_at == read");
    log_ok(m);
    return true;
}

static void Auto_Teste_ReadAt(void) {
    log_line("--- AUTO-TESTE read_at (arquivo criado AQUI) ---");

    static uint8_t padrao[128];
    static uint8_t lido[128];
    for (int i = 0; i < 128; i++) padrao[i] = (uint8_t)((i * 11 + 5) & 0xFF);

    sys_fat_rm("RDTMP.TST");
    if (sys_fat_write("RDTMP.TST", padrao, 128) != 0) {
        log_alerta("  auto-teste pulado: write falhou");
        return;
    }

    memset(lido, 0, sizeof(lido));
    int n = sys_fat_read_at("RDTMP.TST", lido, 128, 0);

    char m[MSG_LEN];
    s_copy(m, sizeof(m), "  read_at(128 @0) rc=");
    num_cat(m, sizeof(m), (uint32_t)(n < 0 ? 0 : n));
    log_line(m);

    bool conteudo_ok = (memcmp(lido, padrao, 128) == 0);
    if (n == 0 && conteudo_ok) {
        g_readat_conv = 1;
        log_line("  convencao: 0 = sucesso (bancostore), conteudo OK");
    } else if (n == 128 && conteudo_ok) {
        g_readat_conv = 2;
        log_line("  convencao: bytes lidos, conteudo OK");
    } else if (conteudo_ok) {
        g_readat_conv = 1;
        log_line("  retorno atipico, conteudo OK");
    } else {
        log_alerta("  read_at nao entregou o conteudo nem aqui");
    }

    sys_fat_rm("RDTMP.TST");
    Cache_Invalidar();
    log_line("");
}

/* ============================================================================
   [14] TESTE DE ESCRITA — um passo por chamada
============================================================================ */

static uint8_t g_pat[512], g_pat2[128];

static void Escrita_Preparar(void) {
    for (int i = 0; i < 512; i++) g_pat[i]  = (uint8_t)((i * 7  + 3) & 0xFF);
    for (int i = 0; i < 128; i++) g_pat2[i] = (uint8_t)((i * 13 + 1) & 0xFF);
    sys_fat_rm("SCANTEST.TMP");
    sys_fat_rm("SCANTEST.BAK");
    sys_fat_rm("SCANTEST.OLD");
    sys_fat_rm("SCANTESTD");
    Cache_Invalidar();
}

/* Devolve ok do passo N (0..8) */
static bool Escrita_Passo(int n) {
    bool ok = false;
    file_info_t fi;

    switch (n) {
        case 0:
            ok = (sys_fat_write("SCANTEST.TMP", g_pat, 512) == 0);
            if (ok) {
                memset(g_b1, 0, CHUNK);
                int r = sys_fat_read("SCANTEST.TMP", g_b1, 512);
                ok = (r == 512 && memcmp(g_b1, g_pat, 512) == 0);
            }
            if (ok) log_ok("  write + read inteiro (512 B com zeros) ... PASS");
            else    log_falha("  write + read inteiro ................... FALHOU");
            break;

        case 1:
            memset(g_b2, 0, CHUNK);
            ok = Read_At_Raw("SCANTEST.TMP", g_b2, 64, 100) &&
                 memcmp(g_b2, g_pat + 100, 64) == 0;
            if (ok) log_ok("  read_at @100 len 64 .................... PASS");
            else    log_falha("  read_at @100 len 64 .................... FALHOU");
            break;

        case 2:
            ok = (sys_fat_append("SCANTEST.TMP", (const char*)g_pat2, 128) == 0);
            if (ok) ok = (sys_fat_stat("SCANTEST.TMP", &fi) == 0 && fi.size == 640);
            if (ok) {
                memset(g_b2, 0, CHUNK);
                ok = Read_At_Raw("SCANTEST.TMP", g_b2, 128, 512) &&
                     memcmp(g_b2, g_pat2, 128) == 0;
            }
            if (ok) log_ok("  append + stat + cauda .................. PASS");
            else    log_falha("  append + stat + cauda .................. FALHOU");
            break;

        case 3:
            ok = (sys_fat_write_at("SCANTEST.TMP", "LBFWR001", 8, 16) == 0);
            if (ok) {
                memset(g_b2, 0, CHUNK);
                ok = Read_At_Raw("SCANTEST.TMP", g_b2, 8, 16) &&
                     memcmp(g_b2, "LBFWR001", 8) == 0;
            }
            if (ok) log_ok("  write_at + read_at @16 ................. PASS");
            else    log_falha("  write_at + read_at @16 ................. FALHOU");
            break;

        case 4:
            ok = (sys_fat_copy("SCANTEST.TMP", "SCANTEST.BAK") == 0);
            if (ok) {
                memset(g_b1, 0, CHUNK);
                memset(g_b2, 0, CHUNK);
                int n1 = sys_fat_read("SCANTEST.TMP", g_b1, 640);
                int n2 = sys_fat_read("SCANTEST.BAK", g_b2, 640);
                ok = (n1 == 640 && n2 == 640 && memcmp(g_b1, g_b2, 640) == 0);
            }
            if (ok) log_ok("  copy integra (640 B conferidos) ........ PASS");
            else    log_falha("  copy integra ........................... FALHOU");
            break;

        case 5:
            ok = (sys_fat_rename("SCANTEST.BAK", "SCANTEST.OLD") == 0);
            if (ok) ok = (sys_fat_stat("SCANTEST.OLD", &fi) == 0 && fi.size == 640);
            if (ok) log_ok("  rename + stat .......................... PASS");
            else    log_falha("  rename + stat .......................... FALHOU");
            break;

        case 6:
            ok = (sys_fat_rm("SCANTEST.OLD") == 0);
            if (ok) ok = (sys_fat_stat("SCANTEST.OLD", &fi) != 0);
            if (ok) log_ok("  rm + stat negativo ..................... PASS");
            else    log_falha("  rm + stat negativo ..................... FALHOU");
            break;

        case 7:
            ok = (sys_fat_mkdir("SCANTESTD") == 0);
            if (ok) {
                ok = (sys_fat_chdir("SCANTESTD") == 0);
                Voltar_Cwd();
                if (ok) ok = (sys_fat_rm("SCANTESTD") == 0);
            }
            if (ok) log_ok("  mkdir + chdir + rm ..................... PASS");
            else    log_alerta("  mkdir + chdir + rm ..................... FALHOU (limite?)");
            break;

        case 8:
            sys_fat_rm("SCANTEST.TMP");
            sys_fat_rm("SCANTEST.BAK");
            sys_fat_rm("SCANTEST.OLD");
            sys_fat_rm("SCANTESTD");
            ok = (sys_fat_stat("SCANTEST.TMP", &fi) != 0);
            if (ok) log_ok("  limpeza dos arquivos de teste .......... PASS");
            else    log_falha("  limpeza ................................ FALHOU (sobrou TMP)");
            Cache_Invalidar();
            break;
    }
    return ok;
}

/* ============================================================================
   [15] MAQUINA DE ESTADOS
   
   Job_Iniciar prepara a fase. Job_Passo processa UM item e devolve true
   quando a fase terminou. O loop principal chama uma vez por volta,
   redesenha e dorme: a barra anda e o mouse responde.
============================================================================ */

static void Job_Preparar_Dir(void) {
    /* entra no diretorio alvo desta rodada */
    char alvo[PATH_CAP];
    if (g_job_dir_atual < 0) {
        s_copy(alvo, sizeof(alvo), g_job_base);
    } else {
        s_copy(alvo, sizeof(alvo), g_job_base);
        if (!ends_with(alvo, "/")) s_cat(alvo, sizeof(alvo), "/");
        s_cat(alvo, sizeof(alvo), g_job_dirs[g_job_dir_atual]);
    }

    if (!Ir_Para(alvo)) {
        char m[MSG_LEN];
        s_copy(m, sizeof(m), "FALHA ao entrar em ");
        s_cat(m, sizeof(m), alvo);
        log_falha(m);
        s_copy(g_cwd, sizeof(g_cwd), g_job_base);
        Voltar_Cwd();
        return;
    }
    s_copy(g_cwd, sizeof(g_cwd), alvo);

    char h[MSG_LEN];
    s_copy(h, sizeof(h), "=== DIRETORIO: ");
    s_cat(h, sizeof(h), alvo);
    s_cat(h, sizeof(h), " ===");
    log_line(h);

    Coletar_Itens();
}

static void Job_Iniciar(JobFase fase, bool completo) {
    g_job = fase;
    g_job_idx = 0;
    g_job_completo = completo;
    g_job_recursivo = (g_escopo == 1);
    g_job_dir_atual = -1;
    g_job_ndirs = 0;
    g_escrita_pass = 0;
    s_copy(g_job_base, sizeof(g_job_base), g_cwd);

    g_readat_cache_only = false;
    g_readat_divergentes = 0;

    if (fase == JOB_ESCRITA) {
        log_line("--- TESTE DE ESCRITA (round-trip completo) ---");
        Escrita_Preparar();
        Prog_Iniciar("Testando escrita", 9);
        return;
    }

    Job_Preparar_Dir();

    switch (fase) {
        case JOB_INVENTARIO: {
            char h[MSG_LEN];
            s_copy(h, sizeof(h), "--- INVENTARIO: ");
            s_cat(h, sizeof(h), g_cwd);
            s_cat(h, sizeof(h), " ---");
            log_line(h);
            Prog_Iniciar("Inventario", g_nitens > 0 ? g_nitens : 1);
            break;
        }
        case JOB_LEITURA: {
            log_line("--- TESTE DE LEITURA (determinismo + fatias) ---");
            int n = 0;
            for (int i = 0; i < g_nitens; i++)
                if (!(g_itens[i].attr & 0x10) && g_itens[i].size > 0) n++;
            Prog_Iniciar("Testando leitura", n > 0 ? n : 1);
            break;
        }
        case JOB_BANCOS: {
            log_line("--- INTEGRIDADE DO BANCO (.CAT / .TBL) ---");
            int n = 0;
            for (int i = 0; i < g_nitens; i++) {
                if (g_itens[i].attr & 0x10) continue;
                if (ends_with(g_itens[i].nome, ".TBL")) n++;
                else if (ends_with(g_itens[i].nome, ".CAT")) n++;
            }
            Prog_Iniciar("Examinando bancos", n > 0 ? n : 1);
            break;
        }
        case JOB_ORFAOS:
            Prog_Iniciar("Verificando orfaos", 1);
            break;
        case JOB_DRIVER:
            Auto_Teste_ReadAt();
            log_line("--- DRIVER: read_at vs read (mesmo arquivo) ---");
            {
                int n = 0;
                for (int i = 0; i < g_nitens; i++)
                    if (!(g_itens[i].attr & 0x10) && g_itens[i].size > 0 && g_itens[i].size <= 512) n++;
                Prog_Iniciar("Comparando syscalls", n > 0 ? n : 1);
            }
            break;
        default: break;
    }
}

/* Avanca para a proxima fase do ESCANEAR TUDO, ou encerra */
static void Job_Proxima_Fase(void) {
    if (!g_job_completo) {
        /* fase isolada: veredito proprio */
        const char* lbl = "CONCLUIDO";
        switch (g_job) {
            case JOB_INVENTARIO: lbl = "INVENTARIO CONCLUIDO"; break;
            case JOB_LEITURA:    lbl = g_falhas ? "LEITURA COM FALHAS" : "LEITURA OK"; break;
            case JOB_BANCOS:     lbl = g_falhas ? "BANCOS COM FALHAS" : "BANCOS OK"; break;
            case JOB_ORFAOS:     lbl = g_alertas ? "ORFAOS: VER ALERTAS" : "ORFAOS OK"; break;
            case JOB_DRIVER:     lbl = g_readat_cache_only ? "DRIVER read_at COM BUG" : "DRIVER OK"; break;
            default: break;
        }
        Prog_Veredito_Global(g_falhas == 0, g_alertas > 0, lbl);
        Set_Status(lbl);
        g_job = JOB_IDLE;
        return;
    }

    /* encadeia: INVENTARIO -> LEITURA -> BANCOS -> ORFAOS -> DRIVER -> RESUMO */
    JobFase prox = JOB_RESUMO;
    switch (g_job) {
        case JOB_INVENTARIO: prox = JOB_LEITURA; break;
        case JOB_LEITURA:    prox = JOB_BANCOS;  break;
        case JOB_BANCOS:     prox = JOB_ORFAOS;  break;
        case JOB_ORFAOS:     prox = JOB_DRIVER;  break;
        case JOB_DRIVER:     prox = JOB_RESUMO;  break;
        default: break;
    }

    if (prox == JOB_RESUMO) {
        /* se recursivo, ainda ha subpastas? */
        if (g_job_recursivo) {
            if (g_job_dir_atual < 0) {
                /* coleta as subpastas da base */
                s_copy(g_cwd, sizeof(g_cwd), g_job_base);
                Voltar_Cwd();
                Coletar_Itens();
                g_job_ndirs = 0;
                for (int i = 0; i < g_nitens && g_job_ndirs < MAX_DIRS; i++)
                    if (g_itens[i].attr & 0x10) {
                        s_copy(g_job_dirs[g_job_ndirs], NAME_CAP, g_itens[i].nome);
                        g_job_ndirs++;
                    }
                if (g_job_ndirs > 0) {
                    g_job_dir_atual = 0;
                    Job_Iniciar(JOB_INVENTARIO, true);
                    g_job_recursivo = true;
                    return;
                }
            } else if (g_job_dir_atual + 1 < g_job_ndirs) {
                g_job_dir_atual++;
                int salva = g_job_dir_atual;
                Job_Iniciar(JOB_INVENTARIO, true);
                g_job_dir_atual = salva;
                g_job_recursivo = true;
                return;
            }
            s_copy(g_cwd, sizeof(g_cwd), g_job_base);
            Voltar_Cwd();
        }
        g_job = JOB_RESUMO;
        g_job_idx = 0;
        return;
    }

    int salva_dir = g_job_dir_atual;
    bool salva_rec = g_job_recursivo;
    Job_Iniciar(prox, true);
    g_job_dir_atual = salva_dir;
    g_job_recursivo = salva_rec;
}

/* Um passo do job. Devolve true se a fase acabou nesta chamada. */
static bool Job_Passo(void) {
    if (g_job == JOB_IDLE) return false;

    if (g_job == JOB_RESUMO) return true;   /* tratado fora */

    if (g_job == JOB_ESCRITA) {
        if (g_job_idx >= 9) {
            Prog_Fim();
            char s[MSG_LEN];
            s_copy(s, sizeof(s), "  round-trip: ");
            num_cat(s, sizeof(s), (uint32_t)g_escrita_pass);
            s_cat(s, sizeof(s), "/9 PASS");
            log_line(s);
            Prog_Veredito_Global(g_escrita_pass == 9, false,
                                 g_escrita_pass == 9 ? "ESCRITA OK (9/9)" : "ESCRITA COM FALHAS");
            Set_Status(g_escrita_pass == 9 ? "escrita OK" : "escrita com FALHAS");
            g_job = JOB_IDLE;
            return true;
        }
        bool ok = Escrita_Passo(g_job_idx);
        if (ok) g_escrita_pass++;
        g_job_idx++;
        Prog_Avanca(ok);
        return false;
    }

    if (g_job == JOB_ORFAOS) {
        Analisar_Orfaos();
        Prog_Avanca(g_alertas == 0);
        Prog_Fim();
        log_line("");
        Job_Proxima_Fase();
        return true;
    }

    /* fases por item */
    if (g_job_idx >= g_nitens) {
        Prog_Fim();
        if (g_job == JOB_INVENTARIO) {
            char s[MSG_LEN];
            s_copy(s, sizeof(s), "  total: ");
            num_cat(s, sizeof(s), (uint32_t)g_n_arq);
            s_cat(s, sizeof(s), " arquivo(s), ");
            num_cat(s, sizeof(s), (uint32_t)g_n_dir);
            s_cat(s, sizeof(s), " diretorio(s)");
            log_line(s);
        }
        if (g_job == JOB_DRIVER && g_readat_divergentes > 0) {
            g_readat_cache_only = true;
            log_line("");
            log_line("  DIAGNOSTICO: read_at diverge do read inteiro.");
            log_line("  Os DADOS nao estao corrompidos; e bug de driver.");
            log_line("  Verifique o mapeamento de arg4 no stub do int 0x80.");
        }
        log_line("");
        Job_Proxima_Fase();
        return true;
    }

    int i = g_job_idx++;
    Item* it = &g_itens[i];
    bool dir = (it->attr & 0x10) != 0;

    switch (g_job) {
        case JOB_INVENTARIO:
            Prog_Avanca(Passo_Inventario(i));
            break;

        case JOB_LEITURA:
            if (dir || it->size == 0) return false;   /* pula, sem contar */
            Prog_Avanca(Testar_Leitura_Arquivo(it->nome, it->size));
            break;

        case JOB_BANCOS: {
            if (dir) return false;
            bool tbl = ends_with(it->nome, ".TBL");
            bool cat = ends_with(it->nome, ".CAT");
            if (!tbl && !cat) return false;
            int antes = g_falhas;
            Cache_Invalidar();
            if (tbl) Testar_TBL(it->nome, it->size);
            else     Testar_CAT(it->nome, it->size);
            Prog_Avanca(g_falhas == antes);
            break;
        }

        case JOB_DRIVER:
            if (dir || it->size == 0 || it->size > 512) return false;
            Prog_Avanca(Testar_Driver_Arquivo(it->nome, it->size));
            break;

        default: break;
    }
    return false;
}

/* Resumo final do ESCANEAR TUDO */
static void Job_Resumo(void) {
    log_line("=== RESUMO DO LAUDO ===");
    char s[MSG_LEN], sz[24];
    s_copy(s, sizeof(s), "arquivos=");
    num_cat(s, sizeof(s), (uint32_t)g_n_arq);
    s_cat(s, sizeof(s), " diretorios=");
    num_cat(s, sizeof(s), (uint32_t)g_n_dir);
    s_cat(s, sizeof(s), " volume=");
    format_bytes(sz, sizeof(sz), g_bytes_total);
    s_cat(s, sizeof(s), sz);
    log_line(s);

    s_copy(s, sizeof(s), "ok=");
    num_cat(s, sizeof(s), (uint32_t)g_oks);
    s_cat(s, sizeof(s), " alertas=");
    num_cat(s, sizeof(s), (uint32_t)g_alertas);
    s_cat(s, sizeof(s), " falhas=");
    num_cat(s, sizeof(s), (uint32_t)g_falhas);
    log_line(s);
    log_line("");

    char bar[64];
    if (g_falhas == 0 && g_alertas == 0) {
        log_line("VEREDITO: DISCO SAUDAVEL no que as syscalls alcancam.");
        s_copy(bar, sizeof(bar), "EXAME OK - DISCO SAUDAVEL");
        Prog_Veredito_Global(true, false, bar);
        Set_Status("exame OK - disco saudavel");
    } else if (g_falhas == 0) {
        log_line("VEREDITO: dados INTEGROS, mas ha ALERTAS a revisar.");
        if (g_readat_cache_only) {
            log_line("");
            log_line("Os alertas sao do DRIVER read_at, nao dos seus dados.");
        }
        s_copy(bar, sizeof(bar), "DADOS OK - ALERTAS (");
        num_cat(bar, sizeof(bar), (uint32_t)g_alertas);
        s_cat(bar, sizeof(bar), ")");
        Prog_Veredito_Global(true, true, bar);
        Set_Status("dados OK - ver alertas");
    } else {
        log_line("VEREDITO: FALHAS encontradas.");
        log_line("");
        log_line("Encaminhamento:");
        log_line("  MAGIC / header / flag / PK -> recover.elf");
        log_line("  leitura instavel / fatia   -> driver FAT do kernel");
        log_line("  tabela orfa               -> studio.elf ou apagar o .TBL");
        log_line("  perda de dados            -> beckup.elf RESTAURAR");
        s_copy(bar, sizeof(bar), "EXAME COM FALHAS (");
        num_cat(bar, sizeof(bar), (uint32_t)g_falhas);
        s_cat(bar, sizeof(bar), ")");
        Prog_Veredito_Global(false, false, bar);
        Set_Status("exame com FALHAS - ver laudo");
    }
    log_line("");
    log_line("Nota: exame LOGICO. Cluster orfao e cross-link exigem");
    log_line("acesso a FAT bruta (SYS_FATINFO/SYS_FATMAP).");

    Atualizar_Contadores();
    g_job = JOB_IDLE;
}

/* ============================================================================
   [16] NAVEGACAO / EXPORTAR
============================================================================ */

static void Navegar(const char* path) {
    if (g_job != JOB_IDLE) { Set_Status("aguarde o exame terminar"); return; }

    char alvo[PATH_CAP];
    s_copy(alvo, sizeof(alvo), path);

    if (!Ir_Para(alvo)) {
        char m[MSG_LEN];
        s_copy(m, sizeof(m), "Diretorio inacessivel: ");
        s_cat(m, sizeof(m), alvo);
        Set_Status(m);
        Voltar_Cwd();
        return;
    }

    s_copy(g_cwd, sizeof(g_cwd), alvo);
    GUI_Edit_SetText(EditDir, g_cwd);

    log_clear();
    Reset_Contadores();
    prog_ja_rodou = false;
    Cache_Invalidar();
    Job_Iniciar(JOB_INVENTARIO, false);
    Set_Status(g_cwd);
}

static void Subir(void) {
    char novo[PATH_CAP];
    s_copy(novo, sizeof(novo), g_cwd);
    int L = (int)strlen(novo);
    while (L > 1 && novo[L-1] == '/') novo[--L] = '\0';
    while (L > 0 && novo[L-1] != '/') L--;
    if (L <= 1) s_copy(novo, sizeof(novo), "/");
    else novo[L] = '\0';
    Navegar(novo);
}

static void Exportar(void) {
    const char* txt = GUI_Memo_GetText(MemoLog);
    if (!txt || !txt[0]) { Set_Status("laudo vazio"); return; }

    fs_root();
    int rc = sys_fat_write("SCANDISK.TXT", (void*)txt, (uint32_t)strlen(txt));
    Voltar_Cwd();
    Cache_Invalidar();

    char m[MSG_LEN];
    if (rc == 0) {
        s_copy(m, sizeof(m), "Laudo exportado: SCANDISK.TXT (");
        num_cat(m, sizeof(m), (uint32_t)strlen(txt));
        s_cat(m, sizeof(m), " B) na raiz.");
    } else {
        s_copy(m, sizeof(m), "Falha ao exportar o laudo (rc ");
        num_cat(m, sizeof(m), (uint32_t)rc);
        s_cat(m, sizeof(m), ")");
    }
    Set_Status(m);
}

/* ============================================================================
   [17] CALLBACKS — so iniciam o job, nao executam
============================================================================ */

static bool Job_Ocupado(void) {
    if (g_job != JOB_IDLE) { Set_Status("exame em andamento - aguarde"); return true; }
    return false;
}

static void OnIr(void* s)    { (void)s; Navegar(edit_text(EditDir)); }
static void OnSubir(void* s) { (void)s; Subir(); }
static void OnRaiz(void* s)  { (void)s; Navegar("/"); }

static void OnInv(void* s) {
    (void)s;
    if (Job_Ocupado()) return;
    log_clear(); Reset_Contadores(); prog_ja_rodou = false;
    Voltar_Cwd();
    Job_Iniciar(JOB_INVENTARIO, false);
}

static void OnLeit(void* s) {
    (void)s;
    if (Job_Ocupado()) return;
    log_clear(); Reset_Contadores(); prog_ja_rodou = false;
    Voltar_Cwd();
    Job_Iniciar(JOB_LEITURA, false);
}

static void OnBancos(void* s) {
    (void)s;
    if (Job_Ocupado()) return;
    log_clear(); Reset_Contadores(); prog_ja_rodou = false;
    Voltar_Cwd();
    Job_Iniciar(JOB_BANCOS, false);
}

static void OnOrfaos(void* s) {
    (void)s;
    if (Job_Ocupado()) return;
    log_clear(); Reset_Contadores(); prog_ja_rodou = false;
    Voltar_Cwd();
    Job_Iniciar(JOB_ORFAOS, false);
}

static void OnDriver(void* s) {
    (void)s;
    if (Job_Ocupado()) return;
    log_clear(); Reset_Contadores(); prog_ja_rodou = false;
    Voltar_Cwd();
    Job_Iniciar(JOB_DRIVER, false);
}

static void OnTudo(void* s) {
    (void)s;
    if (Job_Ocupado()) return;
    log_clear(); Reset_Contadores(); prog_ja_rodou = false;
    escrita_armada = false;
    Voltar_Cwd();

    log_line("=== LBF SCANDISK v3.5 - EXAME LOGICO ===");
    char m[MSG_LEN];
    s_copy(m, sizeof(m), "Escopo: ");
    s_cat(m, sizeof(m), (g_escopo == 1) ? "RECURSIVO" : "so este diretorio");
    log_line(m);
    s_copy(m, sizeof(m), "Inicio: ");
    s_cat(m, sizeof(m), g_cwd);
    log_line(m);
    log_line("");

    Job_Iniciar(JOB_INVENTARIO, true);
}

static void OnEscr(void* s) {
    (void)s;
    if (Job_Ocupado()) return;
    escrita_armada = true;
    log_clear();
    log_line("=== TESTE DE ESCRITA ARMADO ===");
    log_line("");
    log_line("Cria e remove: SCANTEST.TMP / .BAK / .OLD / SCANTESTD");
    char m[MSG_LEN];
    s_copy(m, sizeof(m), "Diretorio: ");
    s_cat(m, sizeof(m), g_cwd);
    log_line(m);
    log_line("");
    log_line("Se esses nomes existem com dados seus, serao SOBRESCRITOS.");
    log_line(">>> CONFIRMAR executa, ESC cancela. <<<");
    Set_Status("CONFIRMAR teste de escrita");
}

static void OnConfirmar(void* s) {
    (void)s;
    if (Job_Ocupado()) return;
    if (!escrita_armada) { Set_Status("nada armado - clique ESCRITA"); return; }
    escrita_armada = false;
    log_clear(); Reset_Contadores(); prog_ja_rodou = false;
    Voltar_Cwd();
    Job_Iniciar(JOB_ESCRITA, false);
}

static void OnLimpar(void* s) {
    (void)s;
    if (Job_Ocupado()) return;
    log_clear(); Reset_Contadores();
    prog_ja_rodou = false;
    prog_usar_global = false;
    log_line("Laudo limpo.");
    Set_Status("pronto");
}

static void OnExport(void* s) { (void)s; Exportar(); }

static void OnComboEscopo(void* sender) {
    (void)sender;
    if (!ComboEscopo) return;
    int idx = GUI_ComboBoxEx_GetIndex(ComboEscopo);
    g_escopo = (idx == 1) ? 1 : 0;
    Set_Status(g_escopo ? "escopo RECURSIVO" : "escopo LOCAL");
}

/* ============================================================================
   [18] TECLADO
============================================================================ */

static bool Handle_App_Key(char key) {
    if (key == 0) return false;
    unsigned char k = (unsigned char)key;

    if (k == K_ESC) {
        if (escrita_armada) {
            escrita_armada = false;
            log_line("Teste de escrita cancelado.");
            Set_Status("cancelado");
            return true;
        }
        return false;
    }
    if (k == K_F5) { OnTudo(NULL); return true; }

    if (k == 13 || k == 10) {
        if (MyApp.ActiveFocus == EditDir) { Navegar(edit_text(EditDir)); return true; }
        if (MyApp.ActiveFocus == MemoLog) return false;
    }
    return false;
}

/* ============================================================================
   [19] FEEDBACK DOS BOTOES
============================================================================ */

static TGUIControl* Botoes[16];
static int n_botoes = 0;

static void Reg(TGUIControl* b) { if (b && n_botoes < 16) Botoes[n_botoes++] = b; }

static void Button_Press(TGUIControl* b) {
    if (b && b->KernelHandle)
        gui_set_prop((void*)b->KernelHandle, PROP_STATE, 2);
}

static void Buttons_Release(void) {
    for (int i = 0; i < n_botoes; i++)
        if (Botoes[i] && Botoes[i]->KernelHandle)
            gui_set_prop((void*)Botoes[i]->KernelHandle, PROP_STATE, 0);
}

/* ============================================================================
   [20] LAYOUT
============================================================================ */

static void Criar_Layout(void) {
    GUI_CreateLabel(&MyApp, 10, FY_DIR_LBL, "Diretorio:");
    EditDir = GUI_CreateEdit(&MyApp, 85, FY_DIR, 300, 25, "/", NULL);

    BtnIr    = GUI_CreateButton(&MyApp, 395, FY_DIR, BTN_W("IR"),    25, "IR",    OnIr);
    BtnSubir = GUI_CreateButton(&MyApp, 435, FY_DIR, BTN_W("SUBIR"), 25, "SUBIR", OnSubir);
    BtnRaiz  = GUI_CreateButton(&MyApp, 505, FY_DIR, BTN_W("RAIZ"),  25, "RAIZ",  OnRaiz);

    GUI_CreateLabel(&MyApp, 575, FY_DIR_LBL, "Escopo do exame:");
    ComboEscopo = GUI_CreateComboBoxEx(&MyApp, 700, FY_DIR, 190, 22, OnComboEscopo);
    GUI_ComboBoxEx_AddItem(ComboEscopo, "so este diretorio");
    GUI_ComboBoxEx_AddItem(ComboEscopo, "recursivo");
    GUI_ComboBoxEx_SetIndex(ComboEscopo, 0);

    BtnInv    = GUI_CreateButton(&MyApp, 10,  FY_ACT1, 125, 26, "INVENTARIO", OnInv);
    BtnLeit   = GUI_CreateButton(&MyApp, 143, FY_ACT1, 125, 26, "LEITURA",    OnLeit);
    BtnBancos = GUI_CreateButton(&MyApp, 276, FY_ACT1, 125, 26, "BANCOS",     OnBancos);
    BtnOrfaos = GUI_CreateButton(&MyApp, 409, FY_ACT1, 125, 26, "ORFAOS",     OnOrfaos);
    BtnDriver = GUI_CreateButton(&MyApp, 542, FY_ACT1, 125, 26, "DRIVER",     OnDriver);
    BtnEscr   = GUI_CreateButton(&MyApp, 675, FY_ACT1, 125, 26, "ESCRITA",    OnEscr);

    BtnTudo      = GUI_CreateButton(&MyApp, 10,  FY_ACT2, 160, 26, "ESCANEAR TUDO", OnTudo);
    BtnConfirmar = GUI_CreateButton(&MyApp, 180, FY_ACT2, 130, 26, "CONFIRMAR",     OnConfirmar);
    BtnExportar  = GUI_CreateButton(&MyApp, 320, FY_ACT2, 150, 26, "EXPORTAR",      OnExport);
    BtnLimpar    = GUI_CreateButton(&MyApp, 480, FY_ACT2, 130, 26, "LIMPAR",        OnLimpar);

    GUI_CreateLabel(&MyApp, 625, FY_ACT2 + 6, "F5 = escanear tudo");

    GUI_CreateLabel(&MyApp, 10, FY_BAR_LBL, "Progresso:");
    LblCount = GUI_CreateLabel(&MyApp, 120, FY_BAR_LBL,
                               "0 arq  0 dir  0 B  |  ok 0  alertas 0  falhas 0");

    GUI_CreateLabel(&MyApp, 10, FY_LOG_LBL, "Laudo (arraste para selecionar, Ctrl+C copia):");
    MemoLog = GUI_CreateMemo(&MyApp, 10, FY_LOG, 880, 374);
    if (MemoLog && MemoLog->KernelHandle)
        gui_set_prop((void*)MemoLog->KernelHandle, PROP_COLOR, COR_BRANCO);

    LblStatus = GUI_CreateLabel(&MyApp, 10, FY_STAT, "Pronto.");

    Reg(BtnIr); Reg(BtnSubir); Reg(BtnRaiz);
    Reg(BtnInv); Reg(BtnLeit); Reg(BtnBancos); Reg(BtnOrfaos);
    Reg(BtnDriver); Reg(BtnEscr);
    Reg(BtnTudo); Reg(BtnConfirmar); Reg(BtnExportar); Reg(BtnLimpar);
}

/* ============================================================================
   [21] MAIN
============================================================================ */

int main(int argc, char* argv[]) {
    (void)argc; (void)argv;

    static int ultimo_x = 0, ultimo_y = 0, mouse_hold_timer = 0;
    static int click_cooldown = 0, click_quiet = CLICK_QUIET, mouse_down = 0;
    bool primeiro_desenho = true;
    bool ultimo_estado_foco = false;

    graphics_init_app(WIN_W, WIN_H);
    wm_init();

    my_app_slot = OS_IPC_RegisterApp(APP_TITLE, WIN_W, WIN_H);
    if (my_app_slot == -1) return -1;

    graphics_set_slot(my_app_slot);
    GUI_InitApplication(&MyApp, my_app_slot, APP_TITLE, WIN_W, WIN_H);
    if (MyApp.MainWindow) gui_set_prop(MyApp.MainWindow, PROP_COLOR, COR_JANELA);

    Criar_Layout();

    log_line("LBF ScanDisk v3.5 - exame logico do FAT32 e do banco.");
    log_line("");
    log_line("FASES:");
    log_line("  INVENTARIO  entradas, nome duplicado, atributo estranho");
    log_line("  LEITURA     determinismo + fatias read_at");
    log_line("  BANCOS      magic, header vs descritores, flag, PK, next_pk");
    log_line("  ORFAOS      .TBL sem .CAT, .CAT sem tabela, residuos");
    log_line("  DRIVER      read_at vs read: teste de regressao do kernel");
    log_line("  ESCRITA     round-trip de 9 passos (exige CONFIRMAR)");
    log_line("");
    log_line("O exame roda em PASSOS: um arquivo por volta do loop, com");
    log_line("redraw e sleep entre eles. A barra anda e o mouse responde.");
    log_line("");
    log_line("BARRA: azul=rodando verde=OK laranja=alertas vermelho=falhas");
    log_line("");

    fs_root();
    s_copy(g_cwd, sizeof(g_cwd), "/");
    Reset_Contadores();
    Set_Status("pronto - ESCANEAR TUDO ou escolha uma fase");

    if (EditDir && EditDir->KernelHandle) {
        MyApp.ActiveFocus = EditDir;
        g_focused_control = (void*)EditDir->KernelHandle;
        gui_set_prop((void*)EditDir->KernelHandle, PROP_SET_FOCUS, 1);
    }

    Flush_Grafico_Janela();

    while (1) {
        if (IPC_WINDOW_LIST[my_app_slot].is_active == 0) {
            Tratar_Fechamento_Software();
            break;
        }

        bool focado = (IPC_CONTROL->active_focus_slot == my_app_slot);
        bool redraw = false;

        if (primeiro_desenho) { primeiro_desenho = false; redraw = true; }

        if (focado != ultimo_estado_foco) {
            ultimo_estado_foco = focado;
            if (MyApp.MainWindow) ((TForm*)MyApp.MainWindow)->ActiveFocus = focado;
            redraw = true;
        }

        /* ================================================================
           JOB EM PASSOS: um item por volta do loop.
           Isso e o que faz a barra andar E o mouse responder: entre dois
           passos o loop redesenha, processa mouse e dorme 16ms.
           ================================================================ */
        if (g_job == JOB_RESUMO) {
            Job_Resumo();
            redraw = true;
        } else if (g_job != JOB_IDLE) {
            Job_Passo();
            redraw = true;
        }

        /* --- TECLADO --- */
        if (focado) {
            char key = Obter_Tecla_Entrada();
            if (key != 0) {
                if (!Handle_App_Key(key)) GUI_ProcessKeyboard(&MyApp, key);
                redraw = true;
            }
        }

        /* --- MOUSE: tres caminhos, padrao validado --- */
        if (click_cooldown > 0) click_cooldown--;

        if (IPC_WINDOW_LIST[my_app_slot].has_click_event == 1) {
            IPC_WINDOW_LIST[my_app_slot].has_click_event = 0;
            click_quiet = 0;

            if (focado) {
                int rx = IPC_WINDOW_LIST[my_app_slot].local_click_x;
                int ry = IPC_WINDOW_LIST[my_app_slot].local_click_y;
                ultimo_x = rx; ultimo_y = ry;

                if (Combo_Aberto()) {
                    if (click_cooldown == 0) {
                        click_cooldown   = CLICK_COOLDOWN;
                        mouse_down       = 1;
                        mouse_hold_timer = 0;
                        if (GUI_ProcessMouseClick(&MyApp, rx, ry)) redraw = true;
                    }
                }
                else if (Clique_Em_Texto(rx, ry)) {
                    mouse_down       = 1;
                    mouse_hold_timer = 0;
                    events_process_mouse(rx, ry, 1, 0);
                    if (GUI_ProcessMouseClick(&MyApp, rx, ry)) redraw = true;
                }
                else if (click_cooldown == 0) {
                    click_cooldown   = CLICK_COOLDOWN;
                    mouse_hold_timer = 3;
                    mouse_down       = 1;

                    for (int i = 0; i < n_botoes; i++) {
                        if (dentro(Botoes[i], rx, ry)) { Button_Press(Botoes[i]); break; }
                    }

                    events_process_mouse(rx, ry, 1, 0);
                    if (GUI_ProcessMouseClick(&MyApp, rx, ry)) redraw = true;
                }
            }
        } else {
            if (click_quiet < CLICK_QUIET) click_quiet++;
        }

        if (mouse_hold_timer > 0) {
            mouse_hold_timer--;
            if (mouse_hold_timer == 0) { Buttons_Release(); redraw = true; }
        }

        if (click_quiet >= CLICK_QUIET && mouse_down) {
            events_process_mouse(ultimo_x, ultimo_y, 0, 0);
            GUI_MouseRelease(&MyApp);
            mouse_down = 0;
            redraw = true;
        }

        if (redraw) Flush_Grafico_Janela();
        sys_sleep(focado ? 16 : 32);
    }

    sys_exit();
    return 0;
}
