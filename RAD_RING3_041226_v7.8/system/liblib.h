/* ============================================================================
 * liblib.h - Interface Nativa do S.O. LBF-VESA (SDK Ring 3) - v.0.0.5
 * ============================================================================
 * Esta biblioteca é a representação externa do syscall.c. 
 * Sem dependências externas. Pura e nativa.
 * ============================================================================
 */

#ifndef LIBLIB_H
#define LIBLIB_H

/* ============================================================================
 * 1. DEFINIÇÕES DE TIPOS
 * ============================================================================ */
typedef __uint128_t    uint128_t;
typedef __UINT64_TYPE__    uint64_t;
typedef __UINT32_TYPE__    uint32_t;
typedef __UINT16_TYPE__    uint16_t;
typedef __UINT8_TYPE__     uint8_t;

typedef __INT64_TYPE__     int64_t;
typedef __INT32_TYPE__     int32_t;

typedef __INTPTR_TYPE__    intptr_t;
typedef __SIZE_TYPE__      size_t;
typedef __UINTPTR_TYPE__   uintptr_t;
typedef __PTRDIFF_TYPE__   ptrdiff_t;

#ifndef __cplusplus
#define bool  _Bool
#define true  1
#define false 0
#endif

#ifndef NULL
#define NULL ((void*)0)
#endif

typedef __builtin_va_list va_list;
#define va_start(v, l)   __builtin_va_start(v, l)
#define va_end(v)        __builtin_va_end(v)
#define va_arg(v, l)     __builtin_va_arg(v, l)

/* --- 2. ESTRUTURAS DO SISTEMA --- */
typedef struct {
    uint64_t pid;
    char name[16];
    uint32_t state;
    uint64_t cr3;
} TProcessInfo;

typedef struct {
    uint64_t x;
    uint64_t y;
    uint64_t buttons;
} mouse_t;

typedef struct {
    uint64_t lfb_address;
    uint32_t width;
    uint32_t height;
    uint32_t bpp;
    uint32_t pitch;
} vesa_info_t;

// Estrutura simplificada para o STAT retornar os metadados do arquivo
typedef struct {
    uint32_t size;       // Tamanho em bytes
    uint8_t attributes;  // Atributos do FAT32 (0x10 indica se é diretório)
} file_info_t;

typedef struct {
    uint8_t  sec;
    uint8_t  min;
    uint8_t  hour;
    uint8_t  day;
    uint8_t  month;
    uint16_t year;
} rtc_time_t;

/* ============================================================================
   DIAGNOSTICO DE TIMING — usado por sys_timer_stats()
   
   Layout IDENTICO ao timer_stats_t do kernel (drivers/timer.h).
   Todos os campos sao uint64_t: sem padding, sem divergencia de alinhamento.
   Tamanho: 20 * 8 = 160 bytes
============================================================================ */

typedef struct {
    /* configuracao do PIT */
    uint64_t pit_freq_hz;        /* frequencia efetiva programada */
    uint64_t pit_divisor;        /* divisor enviado ao 8254 */
    uint64_t periodo_tsc;        /* ciclos esperados entre ticks */
    /* contadores */
    uint64_t ticks_total;        /* IRQs de timer atendidas */
    uint64_t sched_calls;        /* chamadas ao escalonador */
    uint64_t tsc_freq_est;       /* frequencia estimada da CPU em Hz */
    /* intervalo entre IRQs, em ciclos de TSC */
    uint64_t tsc_boot;
    uint64_t tsc_ultimo;
    uint64_t interval_last;
    uint64_t interval_min;
    uint64_t interval_max;
    uint64_t interval_soma;
    uint64_t interval_n;
    /* custo do handler, em ciclos de TSC */
    uint64_t handler_last;
    uint64_t handler_min;
    uint64_t handler_max;
    uint64_t handler_soma;
    /* anomalias detectadas */
    uint64_t ticks_perdidos;     /* intervalo > 1.5x esperado */
    uint64_t ticks_duplos;       /* intervalo < 0.5x esperado */
    uint64_t handler_longo;      /* handler passou de meio periodo */
} sys_timer_stats_t;

/* ============================================================================
 * 2. TABELA DE SYSCALLS (Sincronizada com syscall.c)
 * ============================================================================ */

#define SYS_OPEN            0
#define SYS_READ            1
#define SYS_WRITE           2
#define SYS_CLOSE           3
#define SYS_CLEAR           4  
#define SYS_MEM_INFO        5
#define SYS_SERIAL_WRITE    6
#define SYS_SERIAL_READ     7
#define SYS_SERIAL_OPEN     8
#define SYS_SERIAL_CLOSE    9

#define SYS_FATLS           10
#define SYS_FATCAT          11
#define SYS_FATRM           12
#define SYS_FATCP           13
#define SYS_FATRENAME       14 //não foi testado ainda so incrementado.
#define SYS_FATAPPEND       15
#define SYS_MKDIR           16
#define SYS_CHDIR           17
#define SYS_XCOPY           18

#define SYS_EXEC            19
#define SYS_EXIT            20
#define SYS_KILL            21
#define SYS_PS              22
#define SYS_GETPID          23
#define SYS_FATSTAT         24 //não foi testado ainda so incrementado.
#define SYS_GET_PS_DATA     25
#define SYS_FATREADDIR      27
#define SYS_FATWRITE        29 // referente ao fat32_file função - fat32_write_file
#define SYS_FATREAD         30
#define SYS_FATREADAT       31
#define SYS_FATWRITEAT      32
#define SYS_FATMKDIR        33
#define SYS_RTC             34

#define SYS_GET_PARAM       40
#define SYS_SLEEP           42
#define SYS_GET_TICKS       43
#define SYS_SBRK            45
#define SYS_AUDIO_SUBMIT    47

#define SYS_NET_SEND        50
#define SYS_NET_RECV        51
#define SYS_NET_GET_MAC     52
#define SYS_DUMP            53

/* NOVAS SYSCALLS DE MEMÓRIA */
#define SYS_GET_TOTAL_MEMORY 54
#define SYS_GET_FREE_MEMORY  55
#define SYS_GET_USED_MEMORY  56


/* A NOVA BASE GRÁFICA */
#define SYS_GET_MOUSE             60
#define SYS_GET_KEY               61
#define SYS_VIDEO_FLIP            62 
#define SYS_GET_LFB_CRITICAL_DATA 63
#define SYS_GET_PCI_DEVICE        67

/* ============================================================================
 * SYSCALL DE DEBUG / LOGS DO KERNEL (RING 0 -> RING 3)
 * ============================================================================ */
#define SYS_READ_KERNEL_LOG  69
/* AUDIO  */
#define SYS_AUDIO_PLAY       70
#define SYS_AUDIO_STOP       71

/* DEBUG DO RING3 */
#define SYS_DEBUG            80

/* DIAGNOSTICO DE TIMING (Timer Lab) */
#define SYS_TIMER_STATS      83
#define SYS_TIMER_RESET      84

/* AUDIO INTEL HDA*/
#define SYS_AUDIO_OPEN       100  // Abre um stream de áudio
#define SYS_AUDIO_WRITE      101  // Envia dados PCM para o stream
#define SYS_AUDIO_CLOSE      102  // Fecha o stream 
#define SYS_AUDIO_SET_VOLUME 103 

/* ============================================================================
 * 3. MOTOR DE INTERRUPÇÃO (Int 0x80)
 * ============================================================================ */

// Declaração da função externa compilada via Assembly (syscall.asm)
extern uint64_t _do_syscall(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);

// Macros de conveniência usadas pelas funções static inline abaixo
#define _syscall(n, a1, a2, a3) _do_syscall((uint64_t)(n), (uint64_t)(a1), (uint64_t)(a2), (uint64_t)(a3), 0, 0)
#define _syscall5(n, a1, a2, a3, a4, a5) _do_syscall((uint64_t)(n), (uint64_t)(a1), (uint64_t)(a2), (uint64_t)(a3), (uint64_t)(a4), (uint64_t)(a5))
/* ============================================================================
 * 4. WRAPPERS DA API (Interface para o Programador)
 * ============================================================================ */

/* --- I/O, Sistema e Arquivos --- */
static inline int      sys_open(char *path) { return (int)_syscall(SYS_OPEN, path, 0, 0); }
static inline int      sys_read(int fd, void *buf, uint32_t size) { return (int)_syscall(SYS_READ, fd, buf, size); }
static inline int      sys_write(int fd, const void *buf, uint32_t size) { return (int)_syscall(SYS_WRITE, fd, buf, size); }
static inline int      sys_close(int fd) {return (int)_do_syscall(SYS_CLOSE, (uintptr_t)fd, 0, 0, 0, 0);}
static inline void     sys_clear() { _syscall(SYS_CLEAR, 0, 0, 0); }
static inline uint64_t sys_get_pid() { return _syscall(SYS_GETPID, 0, 0, 0); }
static inline uint64_t get_system_ticks(void) { return _syscall(SYS_GET_TICKS, 0, 0, 0); }
static inline void     sys_sleep(uint32_t ms) { _syscall(SYS_SLEEP, ms, 0, 0); }
//static inline int      sys_exec(const char* elf_path) {if (!elf_path) return -1; return (int)_syscall(SYS_EXEC, (uint64_t)elf_path, 0, 0);}
//static inline void     sys_exec(const char* elf_path) {_syscall(SYS_EXEC, (uint64_t)elf_path, 0, 0);}
static inline int sys_exec(const char* elf_path) {
    if (!elf_path) return -1;
    return (int)_syscall(SYS_EXEC, (uint64_t)elf_path, 0, 0);
}
static inline void     sys_exit() { _syscall(SYS_EXIT, 0, 0, 0); while(1); }
static inline int      sys_kill(uint64_t pid) {return (int)_syscall(SYS_KILL, pid, 0, 0);}

static inline int putchar(int c) {char ch = (char)c; sys_write(1, &ch, 1); return c; }
static inline char getchar() { char c = 0; while(sys_read(0, &c, 1) == 0); return c; }
static inline int sys_get_ps_data(TProcessInfo* buffer, int max_count) {return (int)_syscall(SYS_GET_PS_DATA, buffer, max_count, 0);}

static inline __attribute__((always_inline)) void* sys_sbrk(intptr_t increment) {return (void*)_syscall(SYS_SBRK, increment, 0, 0);}

/* --- HARDWARE GRÁFICO (A Mágica Ring 3) --- */

// Pega os dados do VESA/Monitor (Substitui o antigo parametro 46)
static inline int get_video_info(vesa_info_t* info) {return (int)_syscall(SYS_GET_LFB_CRITICAL_DATA, info, 0, 0);}

// Pega o estado do Mouse
static inline void get_mouse(mouse_t* data) {_syscall(SYS_GET_MOUSE, data, 0, 0);}

// Pega a Tecla (0 se vazio)
static inline char get_key() {return (char)_syscall(SYS_GET_KEY, 0, 0, 0);}

// Joga o Backbuffer inteiro para a tela de uma vez!
static inline void video_flip(void* backbuffer) {_syscall(SYS_VIDEO_FLIP, backbuffer, 0, 0);}

// Abre a porta (Ex: port_num = 1 para COM1, baud = 9600). Retorna o handleID.
static inline int sys_serial_open(int port_num, uint32_t baud) {
    return (int)_do_syscall(SYS_SERIAL_OPEN, (uint64_t)port_num, (uint64_t)baud, 0, 0, 0);
}

// Envia dados especificando qual ID de porta usar
static inline int sys_serial_write(int port_id, char* data, uint32_t size) {
    return (int)_do_syscall(SYS_SERIAL_WRITE, (uint64_t)port_id, (uint64_t)data, (uint64_t)size, 0, 0);
}

// Lê dados de uma porta específica
static inline int sys_serial_read(int port_id, uint8_t* buffer, uint32_t count) {
    return (int)_do_syscall(SYS_SERIAL_READ, (uint64_t)port_id, (uint64_t)buffer, (uint64_t)count, 0, 0);
}

// Fecha a porta serial liberando o lock (in_use = false) e restaurando o PIC
static inline int sys_serial_close(int port_id) {
    return (int)_do_syscall(SYS_SERIAL_CLOSE, (uint64_t)port_id, 0, 0, 0, 0);
}

/* ========================================================================
   APIs DE ESPAÇO DE USUÁRIO (RING 3) PARA O GERENCIADOR DE ARQUIVOS
   ========================================================================
*/
static inline int sys_fat_ls(void) {return (int)_syscall(SYS_FATLS, 0, 0, 0);}
static inline int sys_fat_cat(const char* filename) {return (int)_syscall(SYS_FATCAT, filename, 0, 0);}
static inline int sys_fat_rm(const char* target) {return (int)_syscall(SYS_FATRM, target, 0, 0);}
static inline int sys_fat_copy(const char* source, const char* dest) {return (int)_syscall(SYS_FATCP, source, dest, 0);}
static inline int sys_fat_mkdir(const char* dirname) {return (int)_syscall(SYS_MKDIR, dirname, 0, 0);}
static inline int sys_fat_chdir(const char* target_dir) {return (int)_syscall(SYS_CHDIR, target_dir, 0, 0);}
static inline int sys_fat_append(const char* filename, const char* data, uint32_t size) {return (int)_do_syscall(SYS_FATAPPEND, (uint64_t)filename, (uint64_t)data, (uint64_t)size, 0, 0);}
static inline int sys_fat_rename(const char* old_name, const char* new_name) {return (int)_syscall(SYS_FATRENAME, old_name, new_name, 0);} //Renomeia ou move um arquivo/diretório no FAT32.
static inline int sys_fat_stat(const char* filename, file_info_t* info) {return (int)_syscall(SYS_FATSTAT, filename, info, 0);} //Obtém informações (tamanho, tipo) de um item.
static inline int sys_fat_readdir(int idx, char* buf, file_info_t* info) {return (int)_syscall(SYS_FATREADDIR, idx, buf, info);}

static inline int sys_get_pci_device(int index, uintptr_t user_dev_ptr) {return (int)_syscall(SYS_GET_PCI_DEVICE, (uint64_t)index, (uint64_t)user_dev_ptr, 0);}

/**
 * @brief Lê as mensagens de log/debug geradas pelo Kernel em tempo real.
 * * @param buffer Ponteiro para o buffer no Ring 3 onde os textos serão copiados.
 * @param max_count Tamanho máximo de bytes que o buffer suporta.
 * @return int Quantidade exata de caracteres novos lidos do Kernel (0 se não houver novos logs).
 */
static inline int sys_read_kernel_log(char* buffer, int max_count) {return (int)_syscall(SYS_READ_KERNEL_LOG, buffer, max_count, 0);}

// Toca um buffer de áudio bloqueando a transição até o DMA receber os dados.
static inline __attribute__((always_inline)) int sys_audio_play(void* buffer, uint32_t size, bool loop) {return (int)_syscall(SYS_AUDIO_PLAY, (uint64_t)buffer, (uint64_t)size, (uint64_t)loop);} 

// Interrompe qualquer reprodução em andamento.
static inline __attribute__((always_inline)) int sys_audio_stop(void) {return (int)_syscall(SYS_AUDIO_STOP, 0, 0, 0);} 

static inline int sys_fat_read(const char* filename, void* buffer, uint32_t size) { return (int)_syscall(SYS_FATREAD, filename, buffer, size); }

// Como o Assembly mapeia RCX para RDX (arg3), garantimos que o tamanho seja passado corretamente.
static inline int sys_fat_write(const char* path, void* buffer, uint32_t size) {return (int)_do_syscall(SYS_FATWRITE, (uintptr_t)path, (uintptr_t)buffer, (uintptr_t)size, 0, 0);}

static inline int sys_net_send(const void *buf, uint16_t len) {return (int)_syscall(SYS_NET_SEND, (uint64_t)(uintptr_t)buf, (uint64_t)len, 0);}
/*sys_net_recv: Certifique-se de passar uma variável inicializada para a contagem de bytes. Exemplo no código do RING3:
uint8_t buffer[2048];
uint16_t len = 0;
int res = sys_net_recv(buffer, &len); */
static inline int sys_net_recv(void *buf, uint16_t *len) {return (int)_syscall(SYS_NET_RECV, (uint64_t)(uintptr_t)buf, (uint64_t)(uintptr_t)len, 0);}
static inline int sys_net_get_mac(uint8_t *out_mac) {return (int)_syscall(SYS_NET_GET_MAC, (uint64_t)(uintptr_t)out_mac, 0, 0);}

// Wrapper para enviar mensagens de debug para o Kernel
static inline int sys_debug(const char* msg) {return (int)_do_syscall(SYS_DEBUG, (uint64_t)msg, 0, 0, 0, 0);}

// ============================================================================
// SYSCALLS DE ÁUDIO (STREAMING CONTÍNUO)
// ============================================================================

/**
 * @brief Abre um stream de áudio para o processo atual.
 * @return ID do stream (0 a 3) ou -1 em caso de erro.
 */
static inline int sys_audio_open(void) {return (int)_syscall(SYS_AUDIO_OPEN, 0, 0, 0);}

/**
 * @brief Escreve dados PCM no stream de áudio aberto.
 * @param stream_id ID retornado por sys_audio_open()
 * @param buffer Ponteiro para o buffer PCM (48kHz, 16-bit, Stereo)
 * @param size Tamanho do buffer em bytes (deve ser múltiplo de 4)
 * @return Número de bytes efetivamente enfileirados ou -1 em erro.
 */
static inline int sys_audio_write(int stream_id, void* buffer, uint32_t size) {return (int)_syscall(SYS_AUDIO_WRITE, (uint64_t)stream_id, (uint64_t)buffer, (uint64_t)size);}

/**
 * @brief Fecha o stream de áudio e libera recursos.
 * @param stream_id ID retornado por sys_audio_open()
 * @return 0 em sucesso.
 */
static inline int sys_audio_close(int stream_id) {return (int)_syscall(SYS_AUDIO_CLOSE, (uint64_t)stream_id, 0, 0);}

static inline int sys_audio_set_volume(uint8_t percent, bool mute) {return (int)_do_syscall(SYS_AUDIO_SET_VOLUME,(uint64_t)percent,(uint64_t)mute, 0, 0, 0);}

static inline int sys_fat_read_at(const char* name, void* buf, uint32_t size, uint32_t off) {return (int)_do_syscall(SYS_FATREADAT, (uint64_t)(uintptr_t)name, (uint64_t)(uintptr_t)buf, (uint64_t)size, (uint64_t)off, 0);}

static inline int sys_fat_write_at(const char* name, const void* buf, uint32_t size, uint32_t off) {return (int)_do_syscall(SYS_FATWRITEAT, (uint64_t)(uintptr_t)name, (uint64_t)(uintptr_t)buf, (uint64_t)size,(uint64_t)off, 0);}

static inline int sys_fat_mkdir_ex(const char* name) {return (int)_do_syscall(SYS_FATMKDIR, (uint64_t)(uintptr_t)name, 0, 0, 0, 0);}

static inline int sys_get_rtc(rtc_time_t* t) {return (int)_syscall(SYS_RTC, t, 0, 0);}

/* ============================================================================
 * SUPORTE A MONITORAMENTO DE MEMÓRIA (RING 3)
 * ============================================================================ */

static inline uint64_t sys_get_total_memory(void) {
    return _syscall(SYS_GET_TOTAL_MEMORY, 0, 0, 0);
}

static inline uint64_t sys_get_free_memory(void) {
    return _syscall(SYS_GET_FREE_MEMORY, 0, 0, 0);
}

static inline uint64_t sys_get_used_memory(void) {
    return _syscall(SYS_GET_USED_MEMORY, 0, 0, 0);
}

/* ============================================================================
   DIAGNOSTICO DE TIMING
   
   sys_timer_stats: preenche a estrutura com o snapshot do PIT/TSC.
                    Retorna 0 em sucesso, negativo em erro.
   
   sys_timer_reset: zera as metricas acumuladas (min/max/soma/anomalias).
                    Nao zera system_ticks nem a estimativa de frequencia.
============================================================================ */

static inline int sys_timer_stats(sys_timer_stats_t* out) {
    return (int)_do_syscall(SYS_TIMER_STATS, (uint64_t)(uintptr_t)out, 0, 0, 0, 0);
}

static inline int sys_timer_reset(void) {
    return (int)_do_syscall(SYS_TIMER_RESET, 0, 0, 0, 0, 0);
}

/* ============================================================================
 * 5. MALLOC E MEMÓRIA
 * ============================================================================ */
#ifndef MALLOC_FUNCS
#define MALLOC_FUNCS
void* malloc(size_t size);
void* calloc(size_t nmemb, size_t size);
void* realloc(void* ptr, size_t size);
void  free(void* ptr);
#endif

#endif // LIBLIB_H
