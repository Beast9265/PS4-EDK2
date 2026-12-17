all: lib.a

clean:
	rm -f lib.a *.o   # syscalls.asm is kept: regenerating it downloads syscalls.master

dl.o: dl.c
	gcc -c -isystem ../freebsd-headers -nostdinc -fno-stack-protector dl.c -o dl.o -fPIE -ffreestanding

crt.o: crt.asm
	nasm -f elf64 crt.asm

syscalls.o: syscalls.asm
	nasm -f elf64 syscalls.asm

syscalls.asm: syscalls.py
	python3 syscalls.py > syscalls.asm

lib.a: crt.o dl.o syscalls.o
	ld -r crt.o dl.o syscalls.o -o lib.a
