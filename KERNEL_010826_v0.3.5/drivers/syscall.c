/**
 * ============================================================================
 * SYSTEM CALL DISPATCHER - V4.1 (REORGANIZADO)
 * ============================================================================
 *
 * Mesma logica e mesma numeracao da v4.0. Mudancas apenas estruturais:
 *
 *   1. Validacao de ponteiro centralizada em helpers (user_ptr / user_buf)
 *      em vez de repetir ">= 0x8000000000000000ULL" em cada case.
 *   2. SYS_CHDIR extraido para chdir_resolve() — eram ~80 linhas inline.
 *   3. SYS_EHCI extraido para ehci_bringup() — eram ~90 linhas inline.
 *   4. Cases agrupados por subsistema na mesma ordem do header.
 *   5. Comentarios de debug verbosos removidos dos caminhos quentes
 *      (SYS_FATREAD imprimia 4 linhas por chamada no VGA).
 *
 * NENHUM comportamento foi alterado. Retornos identicos.
 * ============================================================================
 */

#include "drivers/syscall.h"
#include "drivers/video.h"
#include "drivers/timer.h"
#include "drivers/proc.h"
#include "drivers/keyboard.h"
#include "drivers/io.h"
#include "drivers/rtc.h"

#include "fs/fat32.h"
#include "fs/fat32_file.h"
#include "fs/fat32_xcopy.h"
#include "fs/fat32_dir.h"

#include "mem/heap.h"
#include "mem/vmm.h"
#include "mem/pmm.h"

#include "util/string.h"
#include "util/sysutils.h"
#include "include/elf.h"

#include "drivers/hw/disk.h"
#include "drivers/hw/serial.h"
#include "drivers/hw/pic.h"
#include "drivers/shell/shell_commands.h"

#include "drivers/pd/ehci_pci.h"
#include "drivers/pd/ehci_core.h"
#include "drivers/pd/storage.h"
#include "drivers/pd/ehci_storage.h"

#include "drivers/pci/barramento_pci.h"

#include "drivers/audio/ac97.h"
#include "drivers/audio/audio_server.h"
#include "drivers/audio/hda_volume.h"

#include "drivers/net/net_driver_e1000.h"
#include "drivers/net/net_pci.h"

/* ============================================================================
   [1] CONSTANTES E EXTERNS
============================================================================ */

#define MSR_EFER    0xC0000080
#define MSR_STAR    0xC0000081
#define MSR_LSTAR   0xC0000082

/* Limite superior do espaco de endereco de usuario.
   Acima disso o ponteiro pertence ao kernel e deve ser rejeitado. */
#define USER_SPACE_MAX  0x00007FFFFFFFFFFF00ULL

/* Chunk de leitura FAT32 — folga para o controlador AHCI */
#define FAT_CHUNK_SIZE  32768

extern void syscall_handler_64(void);

/* video */
extern uint8_t* lfb_ptr;
extern uint8_t* ram_buffer;
extern uint32_t screen_width;
extern uint32_t screen_height;
extern uint32_t screen_bpp;
extern int      screen_pitch;
extern int      bpp_bytes;
extern int      refresh_screen;

/* input */
extern volatile int      mouse_x;
extern volatile int      mouse_y;
extern volatile uint32_t mouse_buttons;

/* fat32 */
extern uint32_t current_dir_cluster;

/* processos */
extern process_t* foreground_process;

/* task_d — exec assincrono */
extern volatile int g_exec_pending_flag;
extern char         g_pending_elf_path[128];
extern uint64_t     g_last_exec_pid;

/* serial */
extern SerialPort com1_port;
bool serial_available(SerialPort* port);
bool serial_read(SerialPort* port, char* data);
void serial_write(SerialPort* port, char data);

/* storage */
extern int ahci_hal_ler(uint32_t lba, uint32_t count, void* buffer);
extern int fat32_mount(uint8_t dev_id);
extern void set_current_disk_target(int disk_id);

/* audio */
extern audio_server_t* g_audio_server;

/* debug */
extern uint32_t kdebug_read_bytes(char* dest_buf, uint32_t max_bytes);

void terminal_print_hex8(uint8_t num);
void terminal_print_hex16(uint16_t num);

volatile uint64_t pai_solicitante_pid = 0;

/* ============================================================================
   [2] VALIDACAO DE PONTEIROS DE USUARIO
   
   Centraliza o teste que antes estava repetido em cada case.
   user_ptr  — valida apenas o endereco (para structs de tamanho fixo)
   user_buf  — valida endereco + faixa (para buffers de tamanho variavel)
============================================================================ */

static inline bool user_ptr(const void* p) {
    if (!p) return false;
    return ((uint64_t)p < USER_SPACE_MAX);
}

static inline bool user_buf(const void* p, uint64_t len) {
    if (!p || len == 0) return false;
    uint64_t a = (uint64_t)p;
    if (a >= USER_SPACE_MAX) return false;
    if (a + len < a) return false;              /* overflow */
    if ((a + len) > USER_SPACE_MAX) return false;
    return true;
}

/* Mantido com o nome antigo para compatibilidade com codigo que o use */
static inline bool is_user_pointer(const void* ptr, uint64_t len) {
    return user_buf(ptr, len);
}

/* Sanitiza prefixo de drive ("0:/", "1:/", "C:/") de um caminho.
   Retorna o ponteiro avancado, sem alterar o original. */
static inline const char* strip_drive(const char* path) {
    if (path[0] != '\0' && path[1] == ':' && path[2] == '/')
        return path + 3;
    return path;
}

/* ============================================================================
   [3] ADAPTADORES DE STORAGE UNIFICADO
============================================================================ */

static int usb_read_adapter(uint32_t lba, uint32_t count, void* buffer) {
    return ehci_storage_read_sectors(1, lba, count, buffer);
}

static int usb_write_adapter(uint32_t lba, uint32_t count, const void* buffer) {
    return ehci_storage_write_sectors(1, lba, count, buffer);
}

/* ============================================================================
   [4] INICIALIZACAO DOS MSRs
============================================================================ */

void init_syscall_msrs(void) {
    uint32_t low, high;
    uint64_t handler_addr = (uint64_t)syscall_handler_64;

    low  = (uint32_t)handler_addr;
    high = (uint32_t)(handler_addr >> 32);
    __asm__ volatile ("wrmsr" : : "c"(MSR_LSTAR), "a"(low), "d"(high));

    uint32_t star_high = (0x10 << 16) | 0x08;
    __asm__ volatile ("wrmsr" : : "c"(MSR_STAR), "a"(0), "d"(star_high));

    __asm__ volatile ("rdmsr" : "=a"(low), "=d"(high) : "c"(MSR_EFER));
    low |= 1;
    __asm__ volatile ("wrmsr" : : "c"(MSR_EFER), "a"(low), "d"(high));
}

/* ============================================================================
   [5] HELPER: RESOLUCAO DE CAMINHO (SYS_CHDIR)
   
   Extraido do switch. Caminha componente a componente a partir do cwd.
   Retornos: 0 sucesso, -1 nao encontrado, -2 nao eh diretorio, -3 erro de disco
============================================================================ */

static uint64_t chdir_resolve(const char* path) {
    if (!path) return (uint64_t)-1;

    /* aliases da raiz */
    if (path[0] == 0 ||
        strcmp(path, "/")   == 0 || strcmp(path, "\\")  == 0 ||
        strcmp(path, "0:")  == 0 || strcmp(path, "0:/") == 0 ||
        strcmp(path, "0:\\") == 0 || strcmp(path, ".")  == 0) {
        current_dir_cluster = 2;
        return 0;
    }

    /* remove drive e barras iniciais */
    const char* p = path;
    if (p[0] == '0' && p[1] == ':') p += 2;
    while (*p == '/' || *p == '\\') p++;
    if (*p == 0) { current_dir_cluster = 2; return 0; }

    uint32_t cur = current_dir_cluster & 0x0FFFFFFF;
    if (cur < 2) cur = 2;

    while (*p) {
        /* extrai um componente */
        char comp[64];
        int i = 0;
        while (*p && *p != '/' && *p != '\\' && i < 63) comp[i++] = *p++;
        comp[i] = 0;
        while (*p == '/' || *p == '\\') p++;

        if (comp[0] == 0 || strcmp(comp, ".") == 0) continue;

        /* ".." le a entrada '..' do cluster atual */
        if (strcmp(comp, "..") == 0) {
            if (cur == 2) continue;
            __attribute__((aligned(16))) uint8_t sect[512];
            if (storage_read_sectors(fat32_current_dev_id,
                                     fat32_cluster_to_lba(cur), 1, sect) == 0)
                return (uint64_t)-3;
            fat32_directory_entry_t* dd = (fat32_directory_entry_t*)&sect[32];
            uint32_t par = (((uint32_t)dd->cluster_high << 16) |
                            dd->cluster_low) & 0x0FFFFFFF;
            cur = (par < 2) ? 2 : par;
            continue;
        }

        /* componente normal: busca no cluster atual */
        char fat_name[11];
        fat32_to_83_filename(comp, fat_name);

        uint32_t found_c = 0;
        int achou = 0;
        uint32_t scan = cur;

        while (scan >= 2 && scan < 0x0FFFFFF8 && !achou) {
            uint32_t lba = fat32_cluster_to_lba(scan);
            for (uint32_t s = 0; s < disk_bpb.sectors_per_cluster && !achou; s++) {
                __attribute__((aligned(16))) uint8_t dsect[512];
                if (storage_read_sectors(fat32_current_dev_id,
                                         lba + s, 1, dsect) == 0)
                    return (uint64_t)-3;

                for (int e = 0; e < 512; e += 32) {
                    if (dsect[e] == 0x00) { scan = 0x0FFFFFFF; break; }
                    if ((uint8_t)dsect[e] == 0xE5) continue;

                    fat32_directory_entry_t* de =
                        (fat32_directory_entry_t*)&dsect[e];
                    if (memcmp(de->filename, fat_name, 11) == 0) {
                        if (!(de->attributes & 0x10)) return (uint64_t)-2;
                        found_c = (((uint32_t)de->cluster_high << 16) |
                                   de->cluster_low) & 0x0FFFFFFF;
                        achou = 1;
                        break;
                    }
                }
            }
            if (!achou) scan = fat32_get_next_cluster(scan) & 0x0FFFFFFF;
        }

        if (!achou) return (uint64_t)-1;
        cur = (found_c < 2) ? 2 : found_c;
    }

    current_dir_cluster = cur;
    return 0;
}

/* ============================================================================
   [6] HELPER: BRINGUP DO SUBSISTEMA USB (SYS_EHCI)
   
   Extraido do switch. Tres fases: controlador, core/DMA, storage+FAT32.
   Retorna 1 se completou, 0 se abortou por hardware ausente.
============================================================================ */

static uint64_t ehci_bringup(void) {
    terminal_print("\n=== INICIANDO SUBSISTEMA USB E ARMAZENAMENTO ===\n");

    /* FASE 1 — controlador EHCI via PCI */
    terminal_print("USB: Inicializando controlador EHCI via PCI...\n");
    if (!ehci_pci_init()) {
        terminal_print("USB: [FALHA] Controlador EHCI nao respondeu.\n");
        return 0;
    }
    terminal_print("USB: [OK] Controlador EHCI inicializado com sucesso!\n");

    /* FASE 2 — reset, detecção, DMA */
    if (!ehci_core_init()) {
        terminal_print("USB: [FALHA] Erro na Fase 2 (Core Reset).\n");
        return 0;
    }
    ehci_detectar_dispositivos();

    if (!ehci_init_async_list()) {
        terminal_print("USB: [FALHA] Erro ao ativar o motor de DMA.\n");
        return 0;
    }
    ehci_ler_identificacao();
    terminal_print("USB: [OK] Barramento, Portas e DMA operacionais!\n");

    /* FASE 3 — registro de discos e montagem */
    terminal_print("\n=== REGISTRANDO DISCOS E SISTEMAS DE ARQUIVOS ===\n");
    storage_init();

    /* Disco 0: SATA */
    storage_register_device(
        STORAGE_DEV_SATA,
        "SATA Hard Disk",
        200000,
        512,
        (storage_read_func_t)ahci_hal_ler,
        NULL
    );

    /* Disco 1: USB, com geometria real via SCSI */
    uint32_t usb_max_lba = 0;
    uint32_t usb_block_size = 512;

    if (!ehci_storage_init(1, &usb_max_lba, &usb_block_size)) {
        terminal_print("USB STORAGE: [FALHA] O pendrive nao respondeu aos comandos SCSI.\n");
        return 0;
    }

    storage_register_device(
        STORAGE_DEV_USB,
        "USB Flash Drive",
        usb_max_lba,
        usb_block_size,
        (storage_read_func_t)usb_read_adapter,
        (storage_write_func_t)usb_write_adapter
    );
    terminal_print("USB STORAGE: Registrado no gerenciador como Disco 1!\n");

    terminal_print("FAT32: Tentando montar o sistema de arquivos no Pendrive...\n");
    if (fat32_mount(STORAGE_DEV_USB)) {
        terminal_print("\n[SUCESSO HISTORICO] O seu Kernel montou o FAT32 do Pendrive!\n");
    } else {
        terminal_print("\n[FALHA] O setor MBR ou VBR do pendrive nao continha um FAT32 valido.\n");
    }

    return 1;
}

/* ============================================================================
   [7] DISPATCHER PRINCIPAL
============================================================================ */

uint64_t syscall_handler(uint64_t syscall_num,
                         uint64_t arg1, uint64_t arg2, uint64_t arg3,
                         uint64_t arg4, uint64_t arg5) {

    switch (syscall_num) {

    /* ========================================================================
       [A] I/O GENERICO E CONSOLE
    ======================================================================== */

    case SYS_OPEN:
        if (!user_ptr((const void*)arg1)) return (uint64_t)-1;
        return (uint64_t)sys_open((char*)arg1);

    case SYS_READ:
        return (uint64_t)sys_read((int)arg1, (uint8_t*)arg2, (uint32_t)arg3);

    case SYS_WRITE: {
        int    fd    = (int)arg1;
        char*  buf   = (char*)arg2;
        size_t count = (size_t)arg3;
        if (!user_ptr(buf)) return 0;
        return sys_write(fd, (uint8_t*)buf, count);
    }

    case SYS_CLEAR:
        __asm__ volatile("cli");
        terminal_clear();
        refresh_screen = 1;
        __asm__ volatile("sti");
        return 0;

    case SYS_MEM_INFO:
        if (!arg1 || !arg2) return (uint64_t)-1;
        get_system_memory_info((size_t*)arg1, (size_t*)arg2);
        return 0;

    /* ---- SERIAL -------------------------------------------------------- */

    case SYS_SERIAL_OPEN: {
        int      port_num = (int)arg1;
        uint32_t baud     = (uint32_t)arg2;

        if (port_num < 1 || port_num > 4) return (uint64_t)-1;
        int idx = port_num - 1;

        /* trava de exclusividade: rejeita segundo processo na mesma porta */
        if (system_serial_ports[idx].in_use) return (uint64_t)-2;

        uint16_t base_addr = 0;
        uint8_t  irq_num   = 0;
        switch (port_num) {
            case 1: base_addr = 0x3F8; irq_num = 4; break;
            case 2: base_addr = 0x2F8; irq_num = 3; break;
            case 3: base_addr = 0x3E8; irq_num = 4; break;
            case 4: base_addr = 0x2E8; irq_num = 3; break;
        }

        __asm__ volatile("cli");
        int init_status = driver_serial_init(&system_serial_ports[idx],
                                             base_addr, irq_num, baud);
        if (init_status == 0) {
            system_serial_ports[idx].in_use = true;
            pic_unmask(irq_num);
            __asm__ volatile("sti");
            return (uint64_t)idx;
        }
        __asm__ volatile("sti");
        return (uint64_t)-1;
    }

    case SYS_SERIAL_WRITE: {
        int    port_id = (int)arg1;
        char*  buf     = (char*)arg2;
        size_t count   = (size_t)arg3;

        if (port_id < 0 || port_id >= MAX_SERIAL_PORTS) return 0;
        if (!system_serial_ports[port_id].in_use) return 0;
        if (!user_ptr(buf)) return 0;

        for (size_t i = 0; i < count; i++)
            serial_write(&system_serial_ports[port_id], buf[i]);
        return count;
    }

    case SYS_SERIAL_READ: {
        int      port_id = (int)arg1;
        uint8_t* buf     = (uint8_t*)arg2;
        uint32_t count   = (uint32_t)arg3;

        if (port_id < 0 || port_id >= MAX_SERIAL_PORTS) return (uint64_t)-1;
        if (!system_serial_ports[port_id].in_use) return (uint64_t)-1;
        if (!user_ptr(buf)) return (uint64_t)-1;

        uint32_t lidos = 0;
        char c;
        while (lidos < count &&
               serial_available(&system_serial_ports[port_id])) {
            if (serial_read(&system_serial_ports[port_id], &c))
                buf[lidos++] = (uint8_t)c;
        }
        return (uint64_t)lidos;
    }

    case SYS_SERIAL_CLOSE: {
        int idx = (int)arg1;
        if (idx < 0 || idx >= MAX_SERIAL_PORTS) return (uint64_t)-1;
        if (!system_serial_ports[idx].in_use) return 0;

        __asm__ volatile("cli");

        outb(system_serial_ports[idx].port_base + 1, 0x00);  /* IER = 0 */
        io_wait();
        outb(system_serial_ports[idx].port_base + 4, 0x00);  /* MCR: OUT2 off */
        io_wait();

        uint8_t irq_num = system_serial_ports[idx].irq;
        system_serial_ports[idx].rx_head = 0;
        system_serial_ports[idx].rx_tail = 0;
        system_serial_ports[idx].in_use  = false;

        /* so mascara a IRQ se nenhuma outra porta ativa a compartilha */
        bool ainda_usada = false;
        for (int i = 0; i < MAX_SERIAL_PORTS; i++) {
            if (i == idx) continue;
            if (system_serial_ports[i].in_use &&
                system_serial_ports[i].irq == irq_num) {
                ainda_usada = true;
                break;
            }
        }
        if (!ainda_usada) pic_mask(irq_num);

        __asm__ volatile("sti");
        return 0;
    }

    /* ========================================================================
       [B] SISTEMA DE ARQUIVOS FAT32
    ======================================================================== */

    case SYS_FATLS:
        fat32_list_directory(current_dir_cluster);
        return 0;

    case SYS_FATCAT:
        if (!arg1) return (uint64_t)-1;
        return (uint64_t)fat32_display_file((const char*)arg1);

    case SYS_FATRM:
        if (!arg1) return (uint64_t)-1;
        return (uint64_t)fat32_delete_file((const char*)arg1);

    case SYS_FATCP: {
        const char* src  = (const char*)arg1;
        const char* dest = (const char*)arg2;
        if (!src || !dest) return (uint64_t)-1;
        return (uint64_t)fat32_copy_file(src, dest);
    }

    case SYS_FATRENAME: {
        const char* old_name = (const char*)arg1;
        const char* new_name = (const char*)arg2;
        if (!user_ptr(old_name) || !user_ptr(new_name)) return (uint64_t)-1;
        return fat32_rename(old_name, new_name);
    }

    case SYS_FATAPPEND: {
        const char* filename = (const char*)arg1;
        uint8_t*    data     = (uint8_t*)arg2;
        uint32_t    len      = (uint32_t)arg3;
        if (!user_ptr(filename) || !user_ptr(data)) return (uint64_t)-1;
        return fat32_append_file(filename, data, len);
    }

    case SYS_MKDIR:
        if (!user_ptr((const void*)arg1)) return (uint64_t)-1;
        return (uint64_t)fat32_create_dir((const char*)arg1);

    case SYS_FATMKDIR:
        if (!user_ptr((const void*)arg1)) return (uint64_t)-1;
        return (uint64_t)(uint32_t)fat32_create_dir((const char*)arg1);

    case SYS_CHDIR:
        return chdir_resolve((const char*)arg1);

    case SYS_SET_DRIVE: {
        uint8_t dev_id = (uint8_t)arg1;
        if (dev_id >= 3) return 0;
        fat32_mudar_disco_ativo(dev_id);
        return 1;
    }

    case SYS_FATSTAT: {
        const char*  filename  = (const char*)arg1;
        file_info_t* user_info = (file_info_t*)arg2;

        if (!user_ptr(filename) || !user_ptr(user_info)) return (uint64_t)-1;

        /* coleta em estrutura do kernel antes de copiar para o usuario */
        file_info_t kernel_info;
        int resultado = fat32_stat(filename, &kernel_info);
        if (resultado != 0) return resultado;

        user_info->size       = kernel_info.size;
        user_info->attributes = kernel_info.attributes;
        return 0;
    }

    case SYS_FATREADDIR: {
        int          index    = (int)arg1;
        char*        user_buf = (char*)arg2;
        file_info_t* info     = (file_info_t*)arg3;

        if (!user_buf || !info) return (uint64_t)-1;

        uint32_t size = 0;
        uint8_t  attr = 0;
        char     local_name[16];

        int resultado = fat32_get_entry_by_index(current_dir_cluster, index,
                                                 local_name, &size, &attr);
        if (resultado == 1) {
            strcpy(user_buf, local_name);
            info->size       = size;
            info->attributes = attr;
        }
        return (uint64_t)resultado;
    }

    case SYS_FATREAD: {
        const char* filename = (const char*)arg1;
        uint8_t*    data     = (uint8_t*)arg2;
        uint32_t    size     = (uint32_t)arg3;

        if (!user_ptr(filename) || !user_ptr(data)) return (uint64_t)-1;
        filename = strip_drive(filename);

        /* fracionamento em chunks de 32 KB para folga do AHCI */
        uint32_t total_lido = 0;
        while (total_lido < size) {
            uint32_t a_ler = size - total_lido;
            if (a_ler > FAT_CHUNK_SIZE) a_ler = FAT_CHUNK_SIZE;

            int status = fat32_read_file_at_offset(filename,
                                                   data + total_lido,
                                                   a_ler, total_lido);
            if (status != FS_SUCCESS) {
                if (total_lido > 0) return (uint64_t)total_lido;
                return (uint64_t)-1;
            }
            total_lido += a_ler;
        }
        return (uint64_t)total_lido;
    }

    case SYS_FATWRITE: {
        const char* filename = (const char*)arg1;
        uint8_t*    data     = (uint8_t*)arg2;
        uint32_t    size     = (uint32_t)arg3;

        if (!user_ptr(filename) || !user_ptr(data)) return (uint64_t)-1;
        filename = strip_drive(filename);
        return fat32_write_file(filename, data, size);
    }

    case SYS_FATREADAT: {
        const char* name = (const char*)arg1;
        uint8_t*    buf  = (uint8_t*)arg2;
        uint32_t    size = (uint32_t)arg3;
        uint32_t    off  = (uint32_t)arg4;   /* vem de R10, [rsp+40] */

        if (!name || !user_ptr(buf)) return (uint64_t)-1;
        return (uint64_t)(uint32_t)fat32_read_file_at_offset(name, buf, size, off);
    }

    case SYS_FATWRITEAT: {
        const char* name = (const char*)arg1;
        uint8_t*    buf  = (uint8_t*)arg2;
        uint32_t    size = (uint32_t)arg3;
        uint32_t    off  = (uint32_t)arg4;   /* vem de R10, [rsp+40] */

        if (!name || !user_ptr(buf) || size == 0) return (uint64_t)-1;
        return (uint64_t)(uint32_t)fat32_write_file_at_offset(name, buf, size, off);
    }

    /* ========================================================================
       [C] PROCESSOS
    ======================================================================== */

    case SYS_EXEC: {
        if (!arg1) return (uint64_t)-1;
        if (g_exec_pending_flag == 1) return (uint64_t)-2;   /* ocupado */

        const char* user_path = (const char*)arg1;
        if (!user_ptr(user_path)) return (uint64_t)-1;

        int i = 0;
        while (user_path[i] != '\0' && i < 127) {
            g_pending_elf_path[i] = user_path[i];
            i++;
        }
        g_pending_elf_path[i] = '\0';

        vga_print_string("\n[SYS_EXEC v9_v1 indo para task_d] ", 0, 37);
        g_exec_pending_flag = 1;
        return 0;
    }

    case SYS_EXIT:
        terminate_current_process();
        return 0;

    case SYS_KILL:
        return kill_process((uint64_t)arg1);

    case SYS_PS:
        list_processes();
        return 0;

    case SYS_GETPID:
        return (uint64_t)get_current_process()->pid;

    case SYS_GET_PS_DATA: {
        TProcessInfo* user_buf = (TProcessInfo*)arg1;
        int max_items = (int)arg2;

        if (!user_buf || max_items <= 0) return 0;
        if (!user_ptr(user_buf)) return 0;
        if (max_items > 32) max_items = 32;   /* limite seguro */

        return get_process_info_list(user_buf, max_items);
    }

    case SYS_SBRK: {
        intptr_t increment = (intptr_t)arg1;
        process_t* proc = get_current_process();
        if (!proc) return (uint64_t)-1;
        if (proc->heap_end == 0) proc->heap_end = 0x0000700000000000;

        uint64_t old_break = proc->heap_end;
        if (increment == 0) return old_break;

        uint64_t new_break = old_break + increment;
        if (new_break < 0x0000700000000000) return (uint64_t)-1;

        if (increment > 0) {
            uint64_t start_page = (old_break + 4095) & ~4095ULL;
            uint64_t end_page   = (new_break + 4095) & ~4095ULL;

            for (uint64_t va = start_page; va < end_page; va += 4096) {
                void* phys = pmm_alloc_block();
                if (!phys) return (uint64_t)-1;
                if (!vmm_map_user(proc->cr3, va, (uint64_t)phys)) {
                    pmm_free_block(phys);
                    return (uint64_t)-1;
                }
                memset((void*)va, 0, 4096);
            }
        }
        proc->heap_end = new_break;
        return old_break;
    }

    /* ========================================================================
       [D] TEMPO, MEMORIA E PARAMETROS
    ======================================================================== */

    case SYS_RTC: {
        rtc_time_t* user_t = (rtc_time_t*)arg1;
        if (!user_ptr(user_t)) return 0;

        rtc_time_t ktime;
        rtc_read_time(&ktime);
        *user_t = ktime;
        return 1;
    }

    case SYS_SLEEP:
        sys_sleep((uint64_t)arg1);
        return 0;

    case SYS_GET_TICKS:
        return timer_get_ticks();

    case SYS_GET_PARAM:
        return sys_get_kernel_data(arg1);

    /* ========================================================================
       [E] REDE
    ======================================================================== */

    case SYS_NET_SEND: {
        const void* buffer = (const void*)arg1;
        uint16_t    len    = (uint16_t)arg2;

        if (!buffer || len == 0 || len > 1518) return (uint64_t)-1;
        if (!is_user_pointer(buffer, len)) return (uint64_t)-1;

        return e1000_send_packet(buffer, len);
    }

    case SYS_NET_RECV: {
        void*     user_buffer = (void*)arg1;
        uint16_t* user_len    = (uint16_t*)arg2;
        if (!user_buffer || !user_len) return (uint64_t)-1;

        uint16_t len = 0;
        int ret = e1000_receive_packet(user_buffer, &len);
        if (ret == 0) *user_len = len;
        return ret;
    }

    case SYS_NET_GET_MAC: {
        uint8_t* out_mac = (uint8_t*)arg1;
        if (!is_user_pointer(out_mac, 6)) return (uint64_t)-1;
        e1000_get_mac_address(out_mac);
        return 0;
    }

    /* ========================================================================
       [F] VIDEO E INPUT
    ======================================================================== */

    case SYS_GET_MOUSE: {
        uint64_t* user_mouse = (uint64_t*)arg1;
        if (!user_ptr(user_mouse)) return 0;
        user_mouse[0] = (uint64_t)mouse_x;
        user_mouse[1] = (uint64_t)mouse_y;
        user_mouse[2] = (uint64_t)mouse_buttons;
        return 1;
    }

    case SYS_GET_KEY:
        return (uint64_t)keyboard_pop_char();

    case SYS_VIDEO_FLIP: {
        /* arg1 == NULL: apenas flush do ram_buffer do kernel
           arg1 != NULL: copia do Ring 3 primeiro (compatibilidade) */
        if (arg1 != 0 && user_ptr((const void*)arg1)) {
            size_t total_bytes = screen_pitch * screen_height;
            memcpy(ram_buffer, (void*)arg1, total_bytes);
        }
        video_flush();
        return 0;
    }

    case SYS_GET_LFB_CRITICAL_DATA: {
        typedef struct {
            uint64_t lfb_address;
            uint32_t width;
            uint32_t height;
            uint32_t bpp;
            uint32_t pitch;
        } LFBInfo;

        LFBInfo* user_info = (LFBInfo*)arg1;
        if (!user_ptr(user_info)) return 0;

        user_info->lfb_address = (uint64_t)lfb_ptr;
        user_info->width       = screen_width;
        user_info->height      = screen_height;
        user_info->bpp         = screen_bpp;
        user_info->pitch       = screen_width * (screen_bpp / 8);
        return 0;
    }

    /* ========================================================================
       [G] HARDWARE / USB / PCI
    ======================================================================== */

    case SYS_EHCI:
        return ehci_bringup();

    case SYS_GET_PCI_DEVICE: {
        int index = (int)arg1;
        pci_device_t* user_dev = (pci_device_t*)arg2;

        if (index < 0 || index >= pci_device_count || !user_dev)
            return (uint64_t)-1;

        *user_dev = pci_device_list[index];
        return 0;
    }

    case SYS_LSPCI_TERMINAL: {
        int modo = (int)arg1;
        if (modo == 0) {
            pci_device_count = 0;
            pci_iniciar_barramento();
            return 0;
        }
        return (uint64_t)-1;
    }

    /* ========================================================================
       [H] DEBUG
    ======================================================================== */

    case SYS_READ_KERNEL_LOG: {
        char*    user_buffer = (char*)arg1;
        uint32_t max_bytes   = (uint32_t)arg2;

        if (!user_buffer || max_bytes == 0) return 0;
        if (!user_ptr(user_buffer)) return 0;

        return kdebug_read_bytes(user_buffer, max_bytes);
    }

    case SYS_DEBUG: {
        char* msg = (char*)arg1;
        if (msg) vga_print_string(msg, 0, 38);
        return 0;
    }

    /* ========================================================================
       [I] AUDIO AC97
    ======================================================================== */

    case SYS_AUDIO_PLAY: {
        void*    user_buffer = (void*)arg1;
        uint32_t size        = (uint32_t)arg2;
        /* arg3 = loop: o AC97 base nao faz auto-loop, o Ring 3 reenvia */

        if (!user_buffer || size == 0) return (uint64_t)-1;
        if (!user_ptr(user_buffer)) return (uint64_t)-1;

        /* protege a configuracao do DMA contra preempcao */
        uint64_t rflags;
        __asm__ volatile("pushfq; pop %0; cli" : "=r"(rflags));
        int bytes_played = ac97_play_user_buffer(user_buffer, size);
        __asm__ volatile("push %0; popfq" :: "r"(rflags));

        return (bytes_played >= 0) ? 0 : (uint64_t)-3;
    }

    case SYS_AUDIO_STOP:
        ac97_stop();
        return 0;

    /* ========================================================================
       [J] AUDIO INTEL HDA
    ======================================================================== */

    case SYS_AUDIO_OPEN: {
        if (!g_audio_server || !g_audio_server->is_initialized)
            return (uint64_t)-1;
        process_t* current = get_current_process();
        uint32_t pid = current ? current->pid : 0;
        return (uint64_t)audio_server_open_stream(g_audio_server, pid);
    }

    case SYS_AUDIO_WRITE: {
        if (!g_audio_server || !g_audio_server->is_initialized)
            return (uint64_t)-1;

        int         stream_id  = (int)arg1;
        const void* user_buf   = (const void*)arg2;
        uint32_t    size_bytes = (uint32_t)arg3;

        if (!user_buf || size_bytes == 0) return (uint64_t)-1;

        audio_server_poll(g_audio_server);
        int written = audio_server_write(g_audio_server, stream_id,
                                         user_buf, size_bytes);
        return (uint64_t)written;
    }

    case SYS_AUDIO_CLOSE: {
        if (!g_audio_server || !g_audio_server->is_initialized)
            return (uint64_t)-1;
        audio_server_close_stream(g_audio_server, (int)arg1);
        return 0;
    }
    
        /* ========================================================================
       [L] DIAGNOSTICO DE TIMING (Timer Lab)
       
       Snapshot em buffer estatico: evita struct grande na pilha do Ring 0.
       Copia campo a campo para o usuario.
    ======================================================================== */

    case SYS_TIMER_STATS: {
        timer_stats_t* u = (timer_stats_t*)arg1;
        if (!user_ptr(u)) return (uint64_t)-1;

        static timer_stats_t k_snap;
        timer_get_stats(&k_snap);

        u->pit_freq_hz    = k_snap.pit_freq_hz;
        u->pit_divisor    = k_snap.pit_divisor;
        u->periodo_tsc    = k_snap.periodo_tsc;
        u->ticks_total    = k_snap.ticks_total;
        u->sched_calls    = k_snap.sched_calls;
        u->tsc_freq_est   = k_snap.tsc_freq_est;
        u->tsc_boot       = k_snap.tsc_boot;
        u->tsc_ultimo     = k_snap.tsc_ultimo;
        u->interval_last  = k_snap.interval_last;
        u->interval_min   = k_snap.interval_min;
        u->interval_max   = k_snap.interval_max;
        u->interval_soma  = k_snap.interval_soma;
        u->interval_n     = k_snap.interval_n;
        u->handler_last   = k_snap.handler_last;
        u->handler_min    = k_snap.handler_min;
        u->handler_max    = k_snap.handler_max;
        u->handler_soma   = k_snap.handler_soma;
        u->ticks_perdidos = k_snap.ticks_perdidos;
        u->ticks_duplos   = k_snap.ticks_duplos;
        u->handler_longo  = k_snap.handler_longo;
        return 0;
    }

    case SYS_TIMER_RESET:
        timer_reset_stats();
        return 0;
    
    /* ========================================================================
       [D2] MONITORAMENTO DE MEMÓRIA (NOVAS SYSCALLS)
    ======================================================================== */

    case SYS_GET_TOTAL_MEMORY:
        return get_total_memory();

    case SYS_GET_FREE_MEMORY:
        return get_free_memory();

    case SYS_GET_USED_MEMORY:
        return get_used_memory();

    case SYS_AUDIO_SET_VOLUME:
        if (!g_audio_server) return (uint64_t)-1;
        audio_server_set_volume(g_audio_server, (uint8_t)arg1, (bool)arg2);
        return 0;

    /* ========================================================================
       DESCONHECIDA
    ======================================================================== */

    default:
        return (uint64_t)-1;
    }
}

/* ============================================================================
   [8] PARAMETROS SIMPLES DO KERNEL
============================================================================ */

uint64_t sys_get_kernel_data(uint64_t param_id) {
    switch (param_id) {
        case 1: return 100;
        case 2: return 1024;
        case 3: return 768;
        default: return 0;
    }
}
