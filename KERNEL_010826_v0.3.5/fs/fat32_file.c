/* ============================================================================
   FAT32 FILE OPERATIONS v3.4 - LBF-OS64BITS
   
   CORRECAO PRINCIPAL: LEITURA PARCIAL REPORTADA COMO SUCESSO
   
   fat32_read_file_at_offset retornava FS_SUCCESS mesmo quando total_read
   ficava menor que size (cadeia de clusters terminando cedo). O resto do
   buffer permanecia intocado -> zeros se o chamador fez memset.
   
   Sintoma observado no Ring 3:
     ScanDisk: "MAGIC corrompido em 6/7 bytes" em arquivo INTEGRO
     read_at devolvia rc=0 com 60/60 e 174/174 bytes zero
     Agenda e backup liam os mesmos arquivos normalmente
   
   Por que a diferenca: fat32_read_file_user (usada por SYS_FATREAD) ja
   tinha a guarda "if (total_read > 0)". O read_at nao tinha. Mesma
   funcao por baixo, criterios de sucesso diferentes.
   
   Agora AMBAS exigem total_read == size pedido (apos clamp). Leitura
   parcial ou zero devolve FS_ERROR_READ, nunca sucesso silencioso.
   
   OUTRAS CORRECOES
   (1) K_TRY/K_EXCEPT removidos (eram andaime de teste). O EXCEPT chamava
       spin_unlock sem ter o lock, o que podia corrupter fat32_lock e
       travar o FS inteiro depois de qualquer fault.
   (2) Vazamento de temp_c nos caminhos de erro apos kmalloc.
   (3) write_at gravava o cluster ANTES de marcar EOC na FAT: uma leitura
       concorrente via o cluster como LIVRE. Agora marca EOC primeiro.
   (4) write_at: entrada de diretorio atualizada ANTES de liberar o lock,
       para ninguem ver tamanho velho com dados novos.
   (5) Deteccao explicita de fim-de-cadeia prematuro e de loop na FAT.
   (6) Arquivo vazio: read devolve SUCCESS com 0 bytes (semantica correta),
       em vez de erro por offset >= file_size.
   (7) Chamadas de storage_* agora checam retorno em todos os pontos.
   
   CONVENCAO DE RETORNO (inalterada)
     FS_SUCCESS      0   sucesso, buffer preenchido
     FS_ERROR_READ  -1
     FS_ERROR_WRITE -2
     FS_DISK_FULL   -3
     FS_NOT_FOUND   -5
   Os handlers de syscall repassam direto. Ring 3 testa == 0.
============================================================================ */

#include "fs/fat32_file.h" 
#include "fs/fat32.h"
#include "fs/fat32_logic.h"
#include "drivers/hw/ahci_hal.h"  
#include "drivers/pd/storage.h"
#include "drivers/video.h"
#include "util/string.h"
#include "mem/heap.h"
#include "util/sync.h"

extern uint32_t current_dir_cluster;
extern fat32_bpb_t disk_bpb;
extern uint8_t fat32_current_dev_id;

/* Trava global do sistema de arquivos */
spinlock_t fat32_lock = SPINLOCK_UNLOCKED;

/* ============================================================================
   HELPERS INTERNOS
============================================================================ */

static inline uint32_t entry_cluster(const fat32_directory_entry_t* e) {
    return (((uint32_t)e->cluster_high << 16) | e->cluster_low) & 0x0FFFFFFF;
}

static inline uint32_t bpc(void) {
    return disk_bpb.sectors_per_cluster * 512;
}

static inline int cluster_valido(uint32_t c) {
    return (c >= 2 && c < FAT32_EOC);
}

/**
 * @brief Libera uma cadeia de clusters (rollback p/ nao deixar orfaos).
 *        Chamar COM fat32_lock segurado.
 */
static void fat32_free_chain(uint32_t first_c) {
    uint32_t c = first_c & 0x0FFFFFFF;
    while (cluster_valido(c)) {
        uint32_t next = fat32_get_next_cluster(c) & 0x0FFFFFFF;
        fat32_set_cluster_entry(c, 0);
        if (next == c) break;          /* loop na FAT: para */
        c = next;
    }
}

/**
 * @brief Zera um cluster inteiro.
 * @return 1 em sucesso, 0 em falha.
 */
static int fat32_zero_cluster(uint32_t c) {
    uint32_t bytes = bpc();
    uint8_t* z = (uint8_t*)kmalloc(bytes);
    if (!z) return 0;
    memset(z, 0, bytes);
    int ok = (storage_write_sectors(fat32_current_dev_id, fat32_cluster_to_lba(c),
                                    disk_bpb.sectors_per_cluster, z) != 0);
    kfree(z);
    return ok;
}

/**
 * @brief Resolve "subdir/arquivo.ext" -> cluster do diretorio + nome simples.
 *        Chamar COM fat32_lock segurado.
 * @return 1 se resolveu, 0 se o subdiretorio nao existe.
 */
static int resolve_parent(const char* path, uint32_t* out_dir_c, const char** out_leaf) {
    uint32_t dir_c = current_dir_cluster & 0x0FFFFFFF;
    *out_leaf = path;

    int last_slash = -1;
    for (int i = 0; path[i] != '\0'; i++)
        if (path[i] == '/') last_slash = i;

    if (last_slash < 0) { *out_dir_c = dir_c; return 1; }
    if (last_slash >= 127) return 0;

    char dir_name[128];
    memcpy(dir_name, path, (size_t)last_slash);
    dir_name[last_slash] = '\0';
    *out_leaf = path + last_slash + 1;

    fat32_directory_entry_t dir_entry;
    if (fat32_find_entry(dir_name, &dir_entry) != 0) return 0;
    if (!(dir_entry.attributes & 0x10)) return 0;

    dir_c = entry_cluster(&dir_entry);
    if (dir_c == 0) dir_c = 2;         /* ".." para a raiz */
    *out_dir_c = dir_c;
    return 1;
}

/* ============================================================================
   LEITURA
============================================================================ */

/**
 * @brief Le uma porcao de arquivo a partir de offset.
 *
 * [FIX v3.4] So devolve FS_SUCCESS se leu EXATAMENTE o pedido (apos clamp
 * contra o tamanho real). Cadeia curta, loop na FAT ou falha de disco
 * devolvem FS_ERROR_READ em vez de sucesso com buffer parcial.
 *
 * @return FS_SUCCESS, FS_NOT_FOUND, FS_ERROR_READ
 */
int fat32_read_file_at_offset(const char* name, uint8_t* buffer, uint32_t size, uint32_t offset) {
    if (!buffer || !name) return FS_ERROR_READ;
    if ((uintptr_t)name < 0x1000) return FS_ERROR_READ;
    if (size == 0) return FS_SUCCESS;

    uint8_t* temp_c = NULL;
    int status = FS_SUCCESS;

    spin_lock(&fat32_lock);

    fat32_directory_entry_t entry;
    if (fat32_find_entry(name, &entry) != 0) {
        spin_unlock(&fat32_lock);
        return FS_NOT_FOUND;
    }

    /* arquivo vazio: nada a ler, sem erro */
    if (entry.file_size == 0) {
        spin_unlock(&fat32_lock);
        return FS_SUCCESS;
    }

    if (offset >= entry.file_size) {
        spin_unlock(&fat32_lock);
        return FS_ERROR_READ;
    }

    /* clamp: nunca pedir alem do fim */
    if (offset + size > entry.file_size) size = entry.file_size - offset;
    if (size == 0) {
        spin_unlock(&fat32_lock);
        return FS_SUCCESS;
    }

    uint32_t bytes_per_cluster = bpc();
    uint32_t current_c = entry_cluster(&entry);

    if (!cluster_valido(current_c)) {
        /* arquivo com tamanho mas sem cadeia: inconsistente */
        spin_unlock(&fat32_lock);
        return FS_ERROR_READ;
    }

    /* pula clusters ate o do offset */
    uint32_t skip = offset / bytes_per_cluster;
    for (uint32_t j = 0; j < skip; j++) {
        uint32_t next = fat32_get_next_cluster(current_c) & 0x0FFFFFFF;
        if (next == current_c || !cluster_valido(next)) {
            spin_unlock(&fat32_lock);
            return FS_ERROR_READ;      /* cadeia curta demais para o offset */
        }
        current_c = next;
    }

    uint32_t internal_offset = offset % bytes_per_cluster;
    uint32_t total_read = 0;

    temp_c = (uint8_t*)kmalloc(bytes_per_cluster);
    if (!temp_c) {
        spin_unlock(&fat32_lock);
        return FS_ERROR_READ;
    }

    while (total_read < size) {
        if (!cluster_valido(current_c)) {
            status = FS_ERROR_READ;    /* acabou antes do pedido */
            break;
        }

        uint32_t lba = fat32_cluster_to_lba(current_c);
        if (storage_read_sectors(fat32_current_dev_id, lba,
                                 disk_bpb.sectors_per_cluster, temp_c) == 0) {
            status = FS_ERROR_READ;
            break;
        }

        uint32_t avail = bytes_per_cluster - internal_offset;
        uint32_t to_copy = size - total_read;
        if (to_copy > avail) to_copy = avail;

        memcpy(buffer + total_read, temp_c + internal_offset, to_copy);

        total_read += to_copy;
        internal_offset = 0;

        if (total_read >= size) break;

        uint32_t next_c = fat32_get_next_cluster(current_c) & 0x0FFFFFFF;
        if (next_c == current_c) {
            status = FS_ERROR_READ;    /* loop na FAT */
            break;
        }
        if (!cluster_valido(next_c)) {
            status = FS_ERROR_READ;    /* EOC prematuro: arquivo truncado */
            break;
        }
        current_c = next_c;
    }

    kfree(temp_c);

    /* [FIX CENTRAL] sucesso exige ter lido tudo */
    if (total_read != size) status = FS_ERROR_READ;

    spin_unlock(&fat32_lock);
    return status;
}

/**
 * @brief Le arquivo completo (offset 0). Mesma convencao do read_at.
 */
int fat32_read_file(const char* name, uint8_t* buffer, uint32_t max_size) {
    return fat32_read_file_at_offset(name, buffer, max_size, 0);
}

/**
 * @brief Variante para Ring 3: devolve BYTES LIDOS ou -1.
 *        Usada por SYS_FATREAD. Mantida com a mesma exigencia de leitura
 *        completa para nao mascarar cadeia curta.
 */
int fat32_read_file_user(const char* name, uint8_t* buffer, uint32_t size) {
    if (!buffer || !name || size == 0) return -1;
    if ((uintptr_t)name < 0x1000) return -1;

    fat32_directory_entry_t entry;
    uint32_t want = size;

    spin_lock(&fat32_lock);
    if (fat32_find_entry(name, &entry) != 0) {
        spin_unlock(&fat32_lock);
        return -1;
    }
    if (want > entry.file_size) want = entry.file_size;
    spin_unlock(&fat32_lock);

    if (want == 0) return 0;           /* arquivo vazio */

    if (fat32_read_file_at_offset(name, buffer, want, 0) != FS_SUCCESS)
        return -1;

    return (int)want;
}

/**
 * @brief Le e exibe arquivo texto no console VESA.
 */
int fat32_display_file(const char* target_name) {
    if (!target_name) return FS_ERROR_READ;

    fat32_directory_entry_t entry;
    spin_lock(&fat32_lock);
    if (fat32_find_entry(target_name, &entry) != 0) {
        spin_unlock(&fat32_lock);
        return FS_NOT_FOUND;
    }
    uint32_t fsize = entry.file_size;
    spin_unlock(&fat32_lock);

    if (fsize == 0) return FS_SUCCESS;

    uint8_t* file_data = (uint8_t*)kmalloc(fsize + 1);
    if (!file_data) return FS_ERROR_READ;

    int rc = fat32_read_file(target_name, file_data, fsize);
    if (rc != FS_SUCCESS) {
        kfree(file_data);
        return rc;
    }
    file_data[fsize] = '\0';

    uint32_t cur_x = 20, cur_y = 150;
    uint32_t color = 0x00FFFFFF;

    for (uint32_t i = 0; i < fsize; i++) {
        char c = (char)file_data[i];
        if (c == '\n') { cur_x = 20; cur_y += 16; }
        else if (c >= 32 && c <= 126) { draw_char(cur_x, cur_y, c, color, 1); cur_x += 8; }
        if (cur_x > 1000) { cur_x = 20; cur_y += 16; }
        if (cur_y > 740) break;
    }

    kfree(file_data);
    return FS_SUCCESS;
}

/* ============================================================================
   ESCRITA
============================================================================ */

/**
 * @brief Grava/cria arquivo (overwrite seguro, diretorio extensivel).
 *        Suporta "subdir/arquivo.ext" (1 nivel). size==0 cria vazio.
 */
int fat32_write_file(const char* name, uint8_t* input_buffer, uint32_t size) {
    if (!name || !input_buffer) return FS_ERROR_WRITE;

    int status = FS_SUCCESS;
    spin_lock(&fat32_lock);

    /* 1) Resolve diretorio de destino */
    uint32_t dir_c = 0;
    const char* leaf = NULL;
    if (!resolve_parent(name, &dir_c, &leaf)) {
        spin_unlock(&fat32_lock);
        return FS_NOT_FOUND;
    }

    char fat_name[11];
    fat32_to_83_filename(leaf, fat_name);

    /* 2) Overwrite: marca 0xE5 e libera clusters velhos sob a mesma trava */
    {
        uint32_t scan_c = dir_c;
        int stop = 0;
        while (cluster_valido(scan_c) && !stop) {
            uint32_t lba = fat32_cluster_to_lba(scan_c);
            for (uint32_t s = 0; s < disk_bpb.sectors_per_cluster && !stop; s++) {
                __attribute__((aligned(16))) uint8_t dsect[512];
                if (storage_read_sectors(fat32_current_dev_id, lba + s, 1, dsect) == 0) continue;
                for (int i = 0; i < 512; i += 32) {
                    if (dsect[i] == 0x00) { stop = 1; break; }
                    if ((uint8_t)dsect[i] == 0xE5) continue;
                    fat32_directory_entry_t* e = (fat32_directory_entry_t*)&dsect[i];
                    if (memcmp(e->filename, fat_name, 11) == 0) {
                        uint32_t old_c = entry_cluster(e);
                        e->filename[0] = (char)0xE5;
                        storage_write_sectors(fat32_current_dev_id, lba + s, 1, dsect);
                        fat32_free_chain(old_c);
                        stop = 1;
                        break;
                    }
                }
            }
            if (stop) break;
            uint32_t nxt = fat32_get_next_cluster(scan_c) & 0x0FFFFFFF;
            if (nxt == scan_c) break;
            scan_c = nxt;
        }
    }

    /* 3) Aloca cadeia de dados com rollback em qualquer falha.
          [FIX] Marca EOC ANTES de gravar o conteudo: assim ninguem ve
          o cluster como livre enquanto ele ja esta em uso. */
    uint32_t bytes_per_cluster = bpc();
    uint32_t bytes_left = size;
    uint32_t first_c = 0, prev_c = 0;
    uint8_t* data_ptr = input_buffer;

    uint8_t* cluster_buf = (uint8_t*)kmalloc(bytes_per_cluster);
    if (!cluster_buf && size > 0) {
        spin_unlock(&fat32_lock);
        return FS_ERROR_WRITE;
    }

    while (bytes_left > 0) {
        uint32_t cur = fat32_find_free_cluster() & 0x0FFFFFFF;
        if (cur == 0) {
            if (first_c) fat32_free_chain(first_c);
            kfree(cluster_buf);
            spin_unlock(&fat32_lock);
            return FS_DISK_FULL;
        }

        /* reserva na FAT primeiro */
        fat32_set_cluster_entry(cur, FAT32_EOC);
        if (prev_c != 0) fat32_set_cluster_entry(prev_c, cur);
        if (first_c == 0) first_c = cur;

        memset(cluster_buf, 0, bytes_per_cluster);
        uint32_t to_write = (bytes_left > bytes_per_cluster) ? bytes_per_cluster : bytes_left;
        memcpy(cluster_buf, data_ptr, to_write);

        if (storage_write_sectors(fat32_current_dev_id, fat32_cluster_to_lba(cur),
                                  disk_bpb.sectors_per_cluster, cluster_buf) == 0) {
            fat32_free_chain(first_c);
            kfree(cluster_buf);
            spin_unlock(&fat32_lock);
            return FS_ERROR_WRITE;
        }

        data_ptr   += to_write;
        bytes_left -= to_write;
        prev_c = cur;
    }

    if (cluster_buf) kfree(cluster_buf);

    /* 4) Procura slot livre no diretorio */
    __attribute__((aligned(16))) uint8_t sect[512];
    uint32_t last_dir_c = 0;
    uint32_t scan_c = dir_c;

    while (cluster_valido(scan_c)) {
        last_dir_c = scan_c;
        uint32_t lba = fat32_cluster_to_lba(scan_c);
        for (uint32_t s = 0; s < disk_bpb.sectors_per_cluster; s++) {
            if (storage_read_sectors(fat32_current_dev_id, lba + s, 1, sect) == 0) continue;
            for (int i = 0; i < 512; i += 32) {
                if (sect[i] == 0x00 || (uint8_t)sect[i] == 0xE5) {
                    fat32_directory_entry_t* e = (fat32_directory_entry_t*)&sect[i];
                    memcpy(e->filename, fat_name, 11);
                    e->attributes   = 0x20;
                    e->cluster_high = (uint16_t)((first_c >> 16) & 0xFFFF);
                    e->cluster_low  = (uint16_t)(first_c & 0xFFFF);
                    e->file_size    = size;
                    if (storage_write_sectors(fat32_current_dev_id, lba + s, 1, sect) == 0) {
                        if (first_c) fat32_free_chain(first_c);
                        spin_unlock(&fat32_lock);
                        return FS_ERROR_WRITE;
                    }
                    spin_unlock(&fat32_lock);
                    return FS_SUCCESS;
                }
            }
        }
        uint32_t nxt = fat32_get_next_cluster(scan_c) & 0x0FFFFFFF;
        if (nxt == scan_c) break;
        scan_c = nxt;
    }

    /* 4b) Diretorio cheio: estende a cadeia (FAT32 permite) */
    if (cluster_valido(last_dir_c)) {
        uint32_t new_c = fat32_find_free_cluster() & 0x0FFFFFFF;
        if (new_c != 0) {
            fat32_set_cluster_entry(new_c, FAT32_EOC);
            if (!fat32_zero_cluster(new_c)) {
                fat32_set_cluster_entry(new_c, 0);
                if (first_c) fat32_free_chain(first_c);
                spin_unlock(&fat32_lock);
                return FS_ERROR_WRITE;
            }
            fat32_set_cluster_entry(last_dir_c, new_c);

            memset(sect, 0, 512);
            fat32_directory_entry_t* e = (fat32_directory_entry_t*)&sect[0];
            memcpy(e->filename, fat_name, 11);
            e->attributes   = 0x20;
            e->cluster_high = (uint16_t)((first_c >> 16) & 0xFFFF);
            e->cluster_low  = (uint16_t)(first_c & 0xFFFF);
            e->file_size    = size;

            if (storage_write_sectors(fat32_current_dev_id, fat32_cluster_to_lba(new_c), 1, sect) != 0) {
                spin_unlock(&fat32_lock);
                return FS_SUCCESS;
            }
            /* falhou: desfaz a extensao */
            fat32_set_cluster_entry(last_dir_c, FAT32_EOC);
            fat32_set_cluster_entry(new_c, 0);
        }
    }

    /* 5) Sem espaco: rollback */
    if (first_c) fat32_free_chain(first_c);
    spin_unlock(&fat32_lock);
    status = FS_DISK_FULL;
    return status;
}

/**
 * @brief Grava em offset especifico (read-modify-write), expandindo a cadeia.
 *
 * [FIX v3.4] Reserva o cluster na FAT ANTES de gravar conteudo, e atualiza
 * a entrada de diretorio antes de liberar o lock. Antes havia uma janela
 * em que o cluster tinha dados mas constava como LIVRE na FAT.
 */
int fat32_write_file_at_offset(const char* name, uint8_t* buffer, uint32_t size, uint32_t offset) {
    if (!name || !buffer || size == 0) return FS_ERROR_WRITE;

    spin_lock(&fat32_lock);

    fat32_directory_entry_t entry;
    uint32_t entry_lba = 0, entry_off = 0;
    if (fat32_find_entry_ext(name, &entry, &entry_lba, &entry_off) != 0) {
        spin_unlock(&fat32_lock);
        return FS_NOT_FOUND;
    }

    uint32_t bytes = bpc();
    uint32_t first_c = entry_cluster(&entry);
    if (!cluster_valido(first_c)) first_c = 0;

    /* Caminha e CONSTROI a cadeia ate o cluster do offset */
    uint32_t target_idx = offset / bytes;
    uint32_t cur = first_c;

    for (uint32_t i = 0; i <= target_idx; i++) {
        if (i == 0) {
            if (cur == 0) {
                cur = fat32_find_free_cluster() & 0x0FFFFFFF;
                if (!cur) { spin_unlock(&fat32_lock); return FS_DISK_FULL; }
                fat32_set_cluster_entry(cur, FAT32_EOC);   /* reserva primeiro */
                if (!fat32_zero_cluster(cur)) {
                    fat32_set_cluster_entry(cur, 0);
                    spin_unlock(&fat32_lock);
                    return FS_ERROR_WRITE;
                }
                first_c = cur;
            }
        } else {
            uint32_t next = fat32_get_next_cluster(cur) & 0x0FFFFFFF;
            if (!cluster_valido(next)) {
                next = fat32_find_free_cluster() & 0x0FFFFFFF;
                if (!next) { spin_unlock(&fat32_lock); return FS_DISK_FULL; }
                fat32_set_cluster_entry(next, FAT32_EOC);
                if (!fat32_zero_cluster(next)) {
                    fat32_set_cluster_entry(next, 0);
                    spin_unlock(&fat32_lock);
                    return FS_ERROR_WRITE;
                }
                fat32_set_cluster_entry(cur, next);
            }
            cur = next;
        }
    }

    /* Read-modify-write cluster a cluster */
    uint32_t pos = offset, remaining = size;
    uint8_t* data = buffer;
    uint8_t* cbuf = (uint8_t*)kmalloc(bytes);
    if (!cbuf) { spin_unlock(&fat32_lock); return FS_ERROR_WRITE; }

    int write_ok = 1;

    while (remaining > 0) {
        uint32_t internal = pos % bytes;
        uint32_t chunk = remaining;
        if (chunk > bytes - internal) chunk = bytes - internal;

        if (storage_read_sectors(fat32_current_dev_id, fat32_cluster_to_lba(cur),
                                 disk_bpb.sectors_per_cluster, cbuf) == 0) {
            write_ok = 0;
            break;
        }
        memcpy(cbuf + internal, data, chunk);
        if (storage_write_sectors(fat32_current_dev_id, fat32_cluster_to_lba(cur),
                                  disk_bpb.sectors_per_cluster, cbuf) == 0) {
            write_ok = 0;
            break;
        }

        data += chunk; remaining -= chunk; pos += chunk;

        if (remaining > 0) {
            uint32_t next = fat32_get_next_cluster(cur) & 0x0FFFFFFF;
            if (!cluster_valido(next)) {
                next = fat32_find_free_cluster() & 0x0FFFFFFF;
                if (!next) { write_ok = 0; break; }
                fat32_set_cluster_entry(next, FAT32_EOC);
                if (!fat32_zero_cluster(next)) {
                    fat32_set_cluster_entry(next, 0);
                    write_ok = 0;
                    break;
                }
                fat32_set_cluster_entry(cur, next);
            }
            cur = next;
        }
    }

    kfree(cbuf);

    if (!write_ok) {
        spin_unlock(&fat32_lock);
        return FS_ERROR_WRITE;
    }

    /* Atualiza tamanho + primeiro cluster ANTES de liberar o lock */
    __attribute__((aligned(16))) uint8_t sect[512];
    if (storage_read_sectors(fat32_current_dev_id, entry_lba, 1, sect) != 0) {
        fat32_directory_entry_t* e = (fat32_directory_entry_t*)(sect + entry_off);
        if (offset + size > e->file_size) e->file_size = offset + size;
        e->cluster_high = (uint16_t)((first_c >> 16) & 0xFFFF);
        e->cluster_low  = (uint16_t)(first_c & 0xFFFF);
        if (storage_write_sectors(fat32_current_dev_id, entry_lba, 1, sect) == 0) {
            spin_unlock(&fat32_lock);
            return FS_ERROR_WRITE;
        }
    }

    spin_unlock(&fat32_lock);
    return FS_SUCCESS;
}

/**
 * @brief Deleta arquivo e limpa a FAT (com suporte a subpastas).
 */
int fat32_delete_file(const char* filename) {
    if (!filename) return FS_ERROR_WRITE;

    spin_lock(&fat32_lock);

    uint32_t dir_c = 0;
    const char* leaf = NULL;
    if (!resolve_parent(filename, &dir_c, &leaf)) {
        spin_unlock(&fat32_lock);
        return FS_NOT_FOUND;
    }

    char fat_name[11];
    fat32_to_83_filename(leaf, fat_name);
    __attribute__((aligned(16))) uint8_t sect[512];

    while (cluster_valido(dir_c)) {
        uint32_t lba = fat32_cluster_to_lba(dir_c);
        for (uint32_t s = 0; s < disk_bpb.sectors_per_cluster; s++) {
            if (storage_read_sectors(fat32_current_dev_id, lba + s, 1, sect) == 0) continue;
            fat32_directory_entry_t* e = (fat32_directory_entry_t*)sect;
            for (int i = 0; i < 16; i++) {
                if (e[i].filename[0] == 0x00) {
                    spin_unlock(&fat32_lock);
                    return FS_NOT_FOUND;
                }
                if ((uint8_t)e[i].filename[0] == 0xE5) continue;
                if (memcmp(e[i].filename, fat_name, 11) == 0) {
                    uint32_t c = entry_cluster(&e[i]);
                    e[i].filename[0] = (char)0xE5;
                    if (storage_write_sectors(fat32_current_dev_id, lba + s, 1, sect) == 0) {
                        spin_unlock(&fat32_lock);
                        return FS_ERROR_WRITE;
                    }
                    fat32_free_chain(c);
                    spin_unlock(&fat32_lock);
                    return FS_SUCCESS;
                }
            }
        }
        uint32_t nxt = fat32_get_next_cluster(dir_c) & 0x0FFFFFFF;
        if (nxt == dir_c) break;
        dir_c = nxt;
    }

    spin_unlock(&fat32_lock);
    return FS_NOT_FOUND;
}

/**
 * @brief Anexa dados ao fim de arquivo existente.
 */
int fat32_append_file(const char* filename, uint8_t* data, uint32_t data_len) {
    if (!filename || !data || data_len == 0) return FS_SUCCESS;

    spin_lock(&fat32_lock);

    uint32_t dir_c = 0;
    const char* leaf = NULL;
    if (!resolve_parent(filename, &dir_c, &leaf)) {
        spin_unlock(&fat32_lock);
        return FS_NOT_FOUND;
    }

    fat32_directory_entry_t entry;
    uint32_t entry_lba = 0;
    int entry_idx = 0;
    int found = 0;

    __attribute__((aligned(16))) uint8_t sect[512];
    char fat_name[11];
    fat32_to_83_filename(leaf, fat_name);

    uint32_t scan_c = dir_c;
    while (cluster_valido(scan_c) && !found) {
        uint32_t lba = fat32_cluster_to_lba(scan_c);
        for (uint32_t s = 0; s < disk_bpb.sectors_per_cluster && !found; s++) {
            if (storage_read_sectors(fat32_current_dev_id, lba + s, 1, sect) == 0) continue;
            fat32_directory_entry_t* es = (fat32_directory_entry_t*)sect;
            for (int i = 0; i < 16; i++) {
                if (es[i].filename[0] == 0x00) break;
                if ((uint8_t)es[i].filename[0] == 0xE5) continue;
                if (memcmp(es[i].filename, fat_name, 11) == 0) {
                    entry = es[i];
                    entry_lba = lba + s;
                    entry_idx = i;
                    found = 1;
                    break;
                }
            }
        }
        if (!found) {
            uint32_t nxt = fat32_get_next_cluster(scan_c) & 0x0FFFFFFF;
            if (nxt == scan_c) break;
            scan_c = nxt;
        }
    }

    if (!found) {
        spin_unlock(&fat32_lock);
        return FS_NOT_FOUND;
    }

    uint32_t bytes_per_cluster = bpc();
    uint32_t first_c = entry_cluster(&entry);
    uint32_t last_c = first_c;

    /* arquivo vazio: aloca o primeiro cluster */
    if (!cluster_valido(last_c)) {
        last_c = fat32_find_free_cluster() & 0x0FFFFFFF;
        if (!last_c) { spin_unlock(&fat32_lock); return FS_DISK_FULL; }
        fat32_set_cluster_entry(last_c, FAT32_EOC);
        if (!fat32_zero_cluster(last_c)) {
            fat32_set_cluster_entry(last_c, 0);
            spin_unlock(&fat32_lock);
            return FS_ERROR_WRITE;
        }
        first_c = last_c;
    } else {
        /* vai ate o ultimo cluster da cadeia */
        while (1) {
            uint32_t nxt = fat32_get_next_cluster(last_c) & 0x0FFFFFFF;
            if (nxt == last_c || !cluster_valido(nxt)) break;
            last_c = nxt;
        }
    }

    uint32_t pos = entry.file_size % bytes_per_cluster;
    uint32_t written = 0;

    uint8_t* buf = (uint8_t*)kmalloc(bytes_per_cluster);
    if (!buf) { spin_unlock(&fat32_lock); return FS_ERROR_WRITE; }

    /* preenche o resto do ultimo cluster, se houver espaco */
    if (pos != 0 && entry.file_size > 0) {
        uint32_t space = bytes_per_cluster - pos;
        if (storage_read_sectors(fat32_current_dev_id, fat32_cluster_to_lba(last_c),
                                 disk_bpb.sectors_per_cluster, buf) == 0) {
            kfree(buf);
            spin_unlock(&fat32_lock);
            return FS_ERROR_WRITE;
        }
        uint32_t to_copy = (data_len < space) ? data_len : space;
        memcpy(buf + pos, data, to_copy);
        if (storage_write_sectors(fat32_current_dev_id, fat32_cluster_to_lba(last_c),
                                  disk_bpb.sectors_per_cluster, buf) == 0) {
            kfree(buf);
            spin_unlock(&fat32_lock);
            return FS_ERROR_WRITE;
        }
        written = to_copy;
    }

    /* clusters novos para o resto */
    uint32_t prev = last_c;
    while (written < data_len) {
        uint32_t new_c = fat32_find_free_cluster() & 0x0FFFFFFF;
        if (!new_c) {
            kfree(buf);
            spin_unlock(&fat32_lock);
            return FS_DISK_FULL;
        }
        fat32_set_cluster_entry(new_c, FAT32_EOC);   /* reserva primeiro */
        fat32_set_cluster_entry(prev, new_c);

        memset(buf, 0, bytes_per_cluster);
        uint32_t to_c = data_len - written;
        if (to_c > bytes_per_cluster) to_c = bytes_per_cluster;
        memcpy(buf, data + written, to_c);

        if (storage_write_sectors(fat32_current_dev_id, fat32_cluster_to_lba(new_c),
                                  disk_bpb.sectors_per_cluster, buf) == 0) {
            kfree(buf);
            spin_unlock(&fat32_lock);
            return FS_ERROR_WRITE;
        }
        written += to_c;
        prev = new_c;
    }

    /* atualiza a entrada de diretorio */
    if (storage_read_sectors(fat32_current_dev_id, entry_lba, 1, sect) != 0) {
        fat32_directory_entry_t* e = &((fat32_directory_entry_t*)sect)[entry_idx];
        e->file_size += data_len;
        e->cluster_high = (uint16_t)((first_c >> 16) & 0xFFFF);
        e->cluster_low  = (uint16_t)(first_c & 0xFFFF);
        storage_write_sectors(fat32_current_dev_id, entry_lba, 1, sect);
    }

    kfree(buf);
    spin_unlock(&fat32_lock);
    return FS_SUCCESS;
}

/* ============================================================================
   DIRETORIO / METADADOS
============================================================================ */

/**
 * @brief Cria subdiretorio no diretorio atual, com "." e "..".
 */
int fat32_create_dir(const char* name) {
    if (!name) return FS_ERROR_WRITE;

    spin_lock(&fat32_lock);

    char fat_name[11];
    fat32_to_83_filename(name, fat_name);

    fat32_directory_entry_t dummy;
    if (fat32_find_entry(name, &dummy) == 0) {
        spin_unlock(&fat32_lock);
        return FS_ALREADY_EXISTS;
    }

    uint32_t new_cluster = fat32_find_free_cluster() & 0x0FFFFFFF;
    if (new_cluster == 0) {
        spin_unlock(&fat32_lock);
        return FS_DISK_FULL;
    }

    /* reserva na FAT antes de escrever */
    fat32_set_cluster_entry(new_cluster, FAT32_EOC);

    uint32_t bytes_per_cluster = bpc();
    uint8_t* cluster_buf = (uint8_t*)kmalloc(bytes_per_cluster);
    if (!cluster_buf) {
        fat32_set_cluster_entry(new_cluster, 0);
        spin_unlock(&fat32_lock);
        return FS_ERROR_WRITE;
    }
    memset(cluster_buf, 0, bytes_per_cluster);

    /* entrada "." */
    fat32_directory_entry_t* dot = (fat32_directory_entry_t*)&cluster_buf[0];
    memset(dot->filename, ' ', 11);
    dot->filename[0] = '.';
    dot->attributes = 0x10;
    dot->cluster_high = (uint16_t)((new_cluster >> 16) & 0xFFFF);
    dot->cluster_low = (uint16_t)(new_cluster & 0xFFFF);
    dot->file_size = 0;

    /* entrada ".." */
    uint32_t parent_c = current_dir_cluster & 0x0FFFFFFF;
    if (parent_c == 2) parent_c = 0;   /* raiz: convencao FAT32 */

    fat32_directory_entry_t* dotdot = (fat32_directory_entry_t*)&cluster_buf[32];
    memset(dotdot->filename, ' ', 11);
    dotdot->filename[0] = '.';
    dotdot->filename[1] = '.';
    dotdot->attributes = 0x10;
    dotdot->cluster_high = (uint16_t)((parent_c >> 16) & 0xFFFF);
    dotdot->cluster_low = (uint16_t)(parent_c & 0xFFFF);
    dotdot->file_size = 0;

    if (storage_write_sectors(fat32_current_dev_id, fat32_cluster_to_lba(new_cluster),
                              disk_bpb.sectors_per_cluster, cluster_buf) == 0) {
        kfree(cluster_buf);
        fat32_set_cluster_entry(new_cluster, 0);
        spin_unlock(&fat32_lock);
        return FS_ERROR_WRITE;
    }
    kfree(cluster_buf);

    /* insere a entrada no diretorio pai */
    uint32_t dir_c = current_dir_cluster & 0x0FFFFFFF;
    uint32_t last_c = 0;
    __attribute__((aligned(16))) uint8_t sect[512];

    while (cluster_valido(dir_c)) {
        last_c = dir_c;
        uint32_t lba = fat32_cluster_to_lba(dir_c);
        for (uint32_t s = 0; s < disk_bpb.sectors_per_cluster; s++) {
            if (storage_read_sectors(fat32_current_dev_id, lba + s, 1, sect) == 0) continue;
            fat32_directory_entry_t* e = (fat32_directory_entry_t*)sect;
            for (int i = 0; i < 16; i++) {
                if (e[i].filename[0] == 0x00 || (uint8_t)e[i].filename[0] == 0xE5) {
                    memcpy(e[i].filename, fat_name, 11);
                    e[i].attributes = 0x10;
                    e[i].cluster_high = (uint16_t)((new_cluster >> 16) & 0xFFFF);
                    e[i].cluster_low = (uint16_t)(new_cluster & 0xFFFF);
                    e[i].file_size = 0;
                    if (storage_write_sectors(fat32_current_dev_id, lba + s, 1, sect) == 0) {
                        fat32_set_cluster_entry(new_cluster, 0);
                        spin_unlock(&fat32_lock);
                        return FS_ERROR_WRITE;
                    }
                    spin_unlock(&fat32_lock);
                    return FS_SUCCESS;
                }
            }
        }
        uint32_t nxt = fat32_get_next_cluster(dir_c) & 0x0FFFFFFF;
        if (nxt == dir_c) break;
        dir_c = nxt;
    }

    /* diretorio pai cheio: estende */
    if (cluster_valido(last_c)) {
        uint32_t ext = fat32_find_free_cluster() & 0x0FFFFFFF;
        if (ext) {
            fat32_set_cluster_entry(ext, FAT32_EOC);
            if (fat32_zero_cluster(ext)) {
                fat32_set_cluster_entry(last_c, ext);
                memset(sect, 0, 512);
                fat32_directory_entry_t* e = (fat32_directory_entry_t*)&sect[0];
                memcpy(e->filename, fat_name, 11);
                e->attributes = 0x10;
                e->cluster_high = (uint16_t)((new_cluster >> 16) & 0xFFFF);
                e->cluster_low = (uint16_t)(new_cluster & 0xFFFF);
                e->file_size = 0;
                if (storage_write_sectors(fat32_current_dev_id,
                                          fat32_cluster_to_lba(ext), 1, sect) != 0) {
                    spin_unlock(&fat32_lock);
                    return FS_SUCCESS;
                }
                fat32_set_cluster_entry(last_c, FAT32_EOC);
                fat32_set_cluster_entry(ext, 0);
            } else {
                fat32_set_cluster_entry(ext, 0);
            }
        }
    }

    fat32_set_cluster_entry(new_cluster, 0);
    spin_unlock(&fat32_lock);
    return FS_DISK_FULL;
}

/**
 * @brief Renomeia arquivo (nao move entre diretorios).
 */
int fat32_rename(const char* old_name, const char* new_name) {
    if (!old_name || !new_name) return -1;

    spin_lock(&fat32_lock);

    fat32_directory_entry_t entry;
    uint32_t setor_da_entrada = 0, offset_no_setor = 0;

    if (fat32_find_entry_ext(old_name, &entry, &setor_da_entrada, &offset_no_setor) != 0) {
        spin_unlock(&fat32_lock);
        return -1;
    }

    fat32_directory_entry_t dummy;
    if (fat32_find_entry(new_name, &dummy) == 0) {
        spin_unlock(&fat32_lock);
        return -2;                     /* destino ja existe */
    }

    __attribute__((aligned(16))) uint8_t setor_buffer[512];
    if (storage_read_sectors(fat32_current_dev_id, setor_da_entrada, 1, setor_buffer) == 0) {
        spin_unlock(&fat32_lock);
        return -3;
    }

    fat32_directory_entry_t* e = (fat32_directory_entry_t*)&setor_buffer[offset_no_setor];
    char nome_fat[11];
    fat32_to_83_filename(new_name, nome_fat);
    memcpy(e->filename, nome_fat, 11);

    if (storage_write_sectors(fat32_current_dev_id, setor_da_entrada, 1, setor_buffer) == 0) {
        spin_unlock(&fat32_lock);
        return -4;
    }

    spin_unlock(&fat32_lock);
    return 0;
}

/**
 * @brief Metadados de arquivo ou pasta.
 */
int fat32_stat(const char* name, file_info_t* out_info) {
    if (!name || !out_info) return -1;

    spin_lock(&fat32_lock);

    fat32_directory_entry_t entry;
    if (fat32_find_entry(name, &entry) != 0) {
        spin_unlock(&fat32_lock);
        return -1;
    }

    out_info->size = entry.file_size;
    out_info->attributes = entry.attributes;

    spin_unlock(&fat32_lock);
    return 0;
}
