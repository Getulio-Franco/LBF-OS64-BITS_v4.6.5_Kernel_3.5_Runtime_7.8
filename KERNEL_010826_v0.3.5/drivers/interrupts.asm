[BITS 64]
SECTION .text

; --- IMPORTAÇÕES ---
extern mouse_handler
extern keyboard_handler 
extern timer_handler
extern syscall_handler    
extern exception_handler
extern serial_irq_handler
extern hda_irq_handler     ; Importação do tratador C do HDA

; --- EXPORTAÇÕES (Hardware e Syscall) ---
global isr_mouse
global isr_keyboard
global isr_timer
global isr_serial
global isr_serial2
global isr_hda             ; Exportação da ISR do HDA
global syscall_int_handler 
global k_setjmp

; --- EXPORTAÇÕES (Exceções 0-31) ---
%assign i 0
%rep 32
    global isr%+i
%assign i i+1
%endrep

; -------------------------------------------------------------------------
; MACROS DE CONTEXTO
; -------------------------------------------------------------------------
%macro PUSH_ALL 0
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
%endmacro

%macro POP_ALL 0
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
%endmacro

; -------------------------------------------------------------------------
; STUB COMUM PARA EXCEÇÕES
; -------------------------------------------------------------------------
isr_common_stub:
    PUSH_ALL          
    mov rdi, rsp      
    call exception_handler
    POP_ALL           
    add rsp, 16       
    iretq             

; -------------------------------------------------------------------------
; MACROS PARA EXCEÇÕES
; -------------------------------------------------------------------------
%macro ISR_NOERRCODE 1
isr%1:
    cli
    push qword 0      
    push qword %1     
    jmp isr_common_stub
%endmacro

%macro ISR_ERRCODE 1
isr%1:
    cli
    push qword %1     
    jmp isr_common_stub
%endmacro

ISR_NOERRCODE 0
ISR_NOERRCODE 1
ISR_NOERRCODE 2
ISR_NOERRCODE 3
ISR_NOERRCODE 4
ISR_NOERRCODE 5
ISR_NOERRCODE 6
ISR_NOERRCODE 7
ISR_ERRCODE   8
ISR_NOERRCODE 9
ISR_ERRCODE   10
ISR_ERRCODE   11
ISR_ERRCODE   12
ISR_ERRCODE   13
ISR_ERRCODE   14
ISR_NOERRCODE 15
ISR_NOERRCODE 16
ISR_ERRCODE   17
ISR_NOERRCODE 18
ISR_NOERRCODE 19
ISR_NOERRCODE 20
ISR_NOERRCODE 21
ISR_NOERRCODE 22
ISR_NOERRCODE 23
ISR_NOERRCODE 24
ISR_NOERRCODE 25
ISR_NOERRCODE 26
ISR_NOERRCODE 27
ISR_NOERRCODE 28
ISR_NOERRCODE 29
ISR_ERRCODE   30
ISR_NOERRCODE 31

; -------------------------------------------------------------------------
; HARDWARE INTERRUPTS (IRQs)
; -------------------------------------------------------------------------
isr_timer:
    push qword 0
    push qword 32
    PUSH_ALL          
    
    mov rdi, rsp      
    call timer_handler  
    mov rsp, rax      

    mov rax, [rsp + 144]
    and rax, 3          
    cmp rax, 3          
    jne .skip_user_segments
    
    mov ax, 0x23      
    mov ds, ax
    mov es, ax
    mov fs, ax    
    mov gs, ax    
    jmp .finish_timer

.skip_user_segments:
    mov ax, 0x10
    mov ds, ax
    mov es, ax

.finish_timer:
    mov al, 0x20      
    out 0x20, al
    
    POP_ALL             
    add rsp, 16       
    iretq  

isr_keyboard:
    push qword 0
    push qword 33
    PUSH_ALL          
    mov rdi, rsp
    call keyboard_handler
    mov al, 0x20      
    out 0x20, al
    POP_ALL
    add rsp, 16       
    iretq

; IRQ4 -> vetor 36 (COM1 / COM3)
isr_serial:
    push qword 0
    push qword 36
    PUSH_ALL
    mov rdi, rsp
    call serial_irq_handler
    mov al, 0x20
    out 0xA0, al
    out 0x20, al
    POP_ALL
    add rsp, 16
    iretq

; IRQ3 -> vetor 35 (COM2 / COM4)   [NOVO]
isr_serial2:
    push qword 0
    push qword 35
    PUSH_ALL
    mov rdi, rsp
    call serial_irq_handler
    mov al, 0x20
    out 0xA0, al
    out 0x20, al
    POP_ALL
    add rsp, 16
    iretq

; --- INTERRUPÇÃO DE HARDWARE DO INTEL HDA (IRQ 11 / Vector 43) ---
isr_hda:
    push qword 0          
    push qword 43         
    PUSH_ALL              
    mov rdi, rsp
    call hda_irq_handler

    mov al, 0x20
    out 0xA0, al           ; EOI PIC Slave
    out 0x20, al           ; EOI PIC Master

    POP_ALL
    add rsp, 16
    iretq

isr_mouse:
    push qword 0          
    push qword 44         
    PUSH_ALL              
    mov rdi, rsp
    call mouse_handler    
    mov al, 0x20
    out 0xA0, al          
    out 0x20, al          
    POP_ALL                
    add rsp, 16           
    iretq                 

; -------------------------------------------------------------------------
; SYSCALL COMPATIBILITY LAYER
; -------------------------------------------------------------------------
syscall_int_handler:
    push qword 0          
    push qword 128        
    PUSH_ALL              

    ; Extrai os argumentos conforme o mapeamento do _do_syscall (userland):
    ;   RAX = num, RDI = a1, RSI = a2, RDX = a3, R10 = a4, R8 = a5
    ; Offsets na pilha apos PUSH_ALL (15 regs x 8 bytes):
    ;   r15=0 r14=8 r13=16 r12=24 r11=32 r10=40 r9=48 r8=56
    ;   rbp=64 rdi=72 rsi=80 rdx=88 rcx=96 rbx=104 rax=112
    mov rdi, [rsp + 112]  ; num  <- RAX
    mov rsi, [rsp + 72]   ; arg1 <- RDI
    mov rdx, [rsp + 80]   ; arg2 <- RSI
    mov rcx, [rsp + 88]   ; arg3 <- RDX
    mov r8,  [rsp + 40]   ; arg4 <- R10   [FIX] era [rsp+96] = RCX = size
    mov r9,  [rsp + 56]   ; arg5 <- R8    (estava certo)

    call syscall_handler
    mov [rsp + 112], rax 

    POP_ALL
    add rsp, 16
    iretq
    
k_setjmp:
    mov [rdi + 0],  rsp
    mov [rdi + 8],  rbp
    
    mov rax, [rsp]
    mov [rdi + 16], rax
    
    mov [rdi + 24], rbx
    mov [rdi + 32], r12
    mov [rdi + 40], r13
    mov [rdi + 48], r14
    mov [rdi + 56], r15
    
    mov dword [rdi + 64], 0
    mov dword [rdi + 68], 0
    
    xor eax, eax
    ret
