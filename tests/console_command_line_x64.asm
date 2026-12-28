; ADR-0050: stands in for the game's function that carries out one line of a
; console script (Address Library ID 23329). It calls the command's function
; where Skyrim 1.6.1170 and 1.7.104 do: "call r10" at +771h, back at +774h.
;
; extern "C" void SkydiagRunCommandLine(void* execute, void* a, void* b, void* c);
; calls execute(a, b, c).

.code

SkydiagRunCommandLine PROC FRAME
	sub rsp, 28h
	.allocstack 28h
	.endprolog
	mov r10, rcx
	mov rcx, rdx
	mov rdx, r8
	mov r8, r9
	jmp NEAR PTR commandCall
	db (771h - ($ - SkydiagRunCommandLine)) dup (0CCh)
commandCall:
	call r10
	test al, al
	add rsp, 28h
	ret
SkydiagRunCommandLine ENDP

END
