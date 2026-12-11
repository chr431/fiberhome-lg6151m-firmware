/* Host-build shim for a kernel tree whose scripts/mod/modpost.c uses the
 * modern ARM32 relocation names.
 *
 * The 6.18 source carries a 2012 glibc elf.h at scripts/mod/elf.h (the
 * Apple/Cygwin fallback), and kbuild puts -I scripts/mod ahead of the system
 * headers, so <elf.h> resolves to that copy. modpost.c's ARM32 addend code
 * then does not compile at all - which makes any rebuild of the kernel tree
 * fail, a config change included (measured 2026-11-20 on /root/v5-kernel-g15:
 * 'R_ARM_MOVW_ABS_NC undeclared'; make -o, touching the object and prepare0's
 * FORCE rule all defeat a skip).
 *
 * Pass it for the host tools only:
 *
 *     make ... HOSTCFLAGS="-include tools/build/host_elf_relocs.h" Image
 *
 * The values are the ones /usr/include/elf.h defines; nothing in the kernel
 * is changed by this header, and a tree whose modpost.c has no ARM32 code
 * does not need it. docs/archive/runbooks/p1-build.md section 2 owns the recipe.
 */
#ifndef V5_HOST_ELF_RELOCS_H
#define V5_HOST_ELF_RELOCS_H
#ifndef R_ARM_CALL
#define R_ARM_CALL 28
#endif
#ifndef R_ARM_JUMP24
#define R_ARM_JUMP24 29
#endif
#ifndef R_ARM_MOVW_ABS_NC
#define R_ARM_MOVW_ABS_NC 43
#endif
#ifndef R_ARM_MOVT_ABS
#define R_ARM_MOVT_ABS 44
#endif
#ifndef R_ARM_THM_MOVW_ABS_NC
#define R_ARM_THM_MOVW_ABS_NC 47
#endif
#ifndef R_ARM_THM_MOVT_ABS
#define R_ARM_THM_MOVT_ABS 48
#endif
#ifndef R_ARM_THM_JUMP19
#define R_ARM_THM_JUMP19 51
#endif
#ifndef R_ARM_THM_JUMP24
#define R_ARM_THM_JUMP24 30
#endif
#endif
