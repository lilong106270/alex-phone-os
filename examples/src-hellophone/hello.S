// hellophone entry payload (P6-S1 example): a minimal freestanding
// ARM64 ELF that writes its greeting and exits. The ABI shown here
// is the Linux svc convention used as a placeholder until the phone
// app runtime (P6-S3 install pipeline + P5 services) fixes the
// native entry contract; the package format does not depend on it.
    .text
    .globl _start
_start:
    mov x8, #64
    mov x0, #1
    adr x1, msg
    mov x2, #12
    svc #0
    mov x8, #93
    mov x0, #0
    svc #0
msg:
    .ascii "HELLO PHONE\n"
