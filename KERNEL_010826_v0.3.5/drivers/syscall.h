/**
 * ============================================================================
 * SYSCALL INTERFACE - V4.1 (REORGANIZADA)
 * ============================================================================
 *
 * Numeracao IDENTICA a v4.0 — nenhum aplicativo precisa ser recompilado.
 * Apenas organizacao interna: agrupamento por subsistema, validacao
 * centralizada de ponteiros, e funcoes auxiliares extraidas do switch.
 *
 * CONVENCAO DE REGISTRADORES (System V ABI estendida):
 *   RAX = ID da syscall
 *   RDI = arg1    RSI = arg2    RDX = arg3
 *   R10 = arg4    R8  = arg5
 *
 * ATENCAO ao stub em interrupts.asm: arg4 vem de [rsp+40] (R10 salvo),
 * NAO de [rsp+96] (RCX). Ver relatorio de correcao do offset.
 * ============================================================================
 */

#ifndef DRIVERS_SYSCALL_H
#define DRIVERS_SYSCALL_H

#include <stdint.h>
#include <stddef.h>

/* ============================================================================
   [A] I/O GENERICO E CONSOLE                                    0..9
============================================================================ */
#define SYS_OPEN                    0
#define SYS_READ                    1
#define SYS_WRITE                   2
#define SYS_CLOSE                   3
#define SYS_CLEAR                   4
#define SYS_MEM_INFO                5
#define SYS_SERIAL_WRITE            6
#define SYS_SERIAL_READ             7
#define SYS_SERIAL_OPEN             8
#define SYS_SERIAL_CLOSE            9

/* ============================================================================
   [B] SISTEMA DE ARQUIVOS FAT32                                 10..18, 24, 27..33
============================================================================ */
#define SYS_FATLS                   10
#define SYS_FATCAT                  11
#define SYS_FATRM                   12
#define SYS_FATCP                   13
#define SYS_FATRENAME               14
#define SYS_FATAPPEND               15
#define SYS_MKDIR                   16
#define SYS_CHDIR                   17
#define SYS_XCOPY                   18
#define SYS_FATSTAT                 24
#define SYS_FATREADDIR              27
#define SYS_SET_DRIVE               28
#define SYS_FATWRITE                29
#define SYS_FATREAD                 30
#define SYS_FATREADAT               31
#define SYS_FATWRITEAT              32
#define SYS_FATMKDIR                33

/* ============================================================================
   [C] PROCESSOS                                                 19..23, 25
============================================================================ */
#define SYS_EXEC                    19
#define SYS_EXIT                    20
#define SYS_KILL                    21
#define SYS_PS                      22
#define SYS_GETPID                  23
#define SYS_GET_PS_DATA             25

/* ============================================================================
   [D] TEMPO, MEMORIA E PARAMETROS                               34, 42..47
============================================================================ */
#define SYS_RTC                     34
#define SYS_GET_PARAM               40
#define SYS_SLEEP                   42
#define SYS_GET_TICKS               43
#define SYS_SBRK                    45
#define SYS_AUDIO_SUBMIT            47   /* reservado */

/* ============================================================================
   [E] REDE                                                      50..52
============================================================================ */
#define SYS_NET_SEND                50
#define SYS_NET_RECV                51
#define SYS_NET_GET_MAC             52

/* NOVAS SYSCALLS DE MEMÓRIA */
#define SYS_GET_TOTAL_MEMORY        54
#define SYS_GET_FREE_MEMORY         55
#define SYS_GET_USED_MEMORY         56

/* ============================================================================
   [F] VIDEO E INPUT                                             60..63
============================================================================ */
#define SYS_GET_MOUSE               60
#define SYS_GET_KEY                 61
#define SYS_VIDEO_FLIP              62
#define SYS_GET_LFB_CRITICAL_DATA   63

/* ============================================================================
   [G] HARDWARE / USB / PCI                                      64..68
============================================================================ */
#define SYS_TESTUSB                 64   /* legado, ver SYS_EHCI */
#define SYS_EHCI                    65
#define SYS_TESTSTORAGE             66   /* legado, ver SYS_EHCI */
#define SYS_GET_PCI_DEVICE          67
#define SYS_LSPCI_TERMINAL          68

/* ============================================================================
   [H] DEBUG                                                     69, 80
============================================================================ */
#define SYS_READ_KERNEL_LOG         69
#define SYS_DEBUG                   80

/* ============================================================================
   [L] DIAGNOSTICO DE TIMING                                     83..84
============================================================================ */
#define SYS_TIMER_STATS             83
#define SYS_TIMER_RESET             84

/* ============================================================================
   [I] AUDIO AC97                                                70..71
============================================================================ */
#define SYS_AUDIO_PLAY              70
#define SYS_AUDIO_STOP              71

/* ============================================================================
   [J] AUDIO INTEL HDA                                           100..103
============================================================================ */
#define SYS_AUDIO_OPEN              100
#define SYS_AUDIO_WRITE             101
#define SYS_AUDIO_CLOSE             102
#define SYS_AUDIO_SET_VOLUME        103

/* ============================================================================
   API PUBLICA
============================================================================ */

void init_syscall_msrs(void);

uint64_t syscall_handler(uint64_t syscall_num,
                         uint64_t arg1, uint64_t arg2, uint64_t arg3,
                         uint64_t arg4, uint64_t arg5);

uint64_t sys_get_kernel_data(uint64_t param_id);

#endif /* DRIVERS_SYSCALL_H */
