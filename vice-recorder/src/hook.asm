; The camera update's callee replaced (game.cpp): the callee runs as it was
; (its register arguments untouched; it takes none on the stack), its
; results are kept over ViceCameraAfter. Entered 8 off 16; 48h puts the
; stack on 16 with room for the callee's home space and the saved results.
EXTERN ViceCameraAfter:PROC
EXTERN g_viceCameraOriginal:QWORD

.code
ViceCameraHook PROC
    sub rsp, 48h
    call qword ptr [g_viceCameraOriginal]
    mov [rsp+20h], rax
    movups [rsp+30h], xmm0
    call ViceCameraAfter
    movups xmm0, [rsp+30h]
    mov rax, [rsp+20h]
    add rsp, 48h
    ret
ViceCameraHook ENDP
END
