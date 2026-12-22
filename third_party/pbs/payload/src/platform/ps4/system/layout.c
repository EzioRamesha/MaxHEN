// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/ps4/system/layout.h"
#include "platform/ps4/system/trampoline.h"
#include <elf.h>
#include <limits.h>
#include <string.h>

static int match(const unsigned char *b, const unsigned char *p, const char *mask) {
  for (size_t i=0; mask[i]; ++i) if (mask[i]=='x' && b[i]!=p[i]) return 0;
  return 1;
}
static int relative(uint64_t at, const unsigned char *p, uint64_t *target) {
  int32_t delta;
  memcpy(&delta,p,4);
  if (delta<0 && at<(uint64_t)-(int64_t)delta) return -1;
  if (delta>0 && at>UINT64_MAX-(uint32_t)delta) return -1;
  *target=delta<0 ? at-(uint64_t)-(int64_t)delta : at+(uint32_t)delta;
  return 0;
}
static int inside(uint64_t address, uint64_t start, size_t size, size_t need) {
  return address>=start && need<=size && address-start<=size-need;
}
static size_t acmgr_stub_size(const unsigned char *stub) {
  if (!memcmp(stub,"\xb0\x01\xc3",3)) return 3;
  if (!memcmp(stub,"\x48\xc7\xc0\x01\x00\x00\x00\xc3",8)) return 8;
  return 0;
}

/* Request-bit whitelist and subsequent credential check in kern_ptrace.
 * Mask only relocations, branch distances and stack frame displacements.
 * Accept original or already-armed first branch, then reconstruct its jump. */
static const unsigned char allow_pattern[] =
  "\x83\xf8\x2a\x77\x1c\x48\xb8\x36\x10\x00\x00\x7e\x02\x00\x00"
  "\x4c\x0f\xa3\xe0\x0f\x83\x02\x02\x00\x00\x85\xdb\x0f\x84\x19\x02\x00\x00"
  "\x4c\x8b\xb5\xb8\xfe\xff\xff\x49\x8b\x46\x08\x48\x8b\x78\x40\xe8\x49\xc4\x04\x00";
static const char allow_mask[] =
  "xxx??xxxxxxxxxxxxxxxx????xxxx????xxx????xxxxxxxxx????";
_Static_assert(sizeof allow_mask == sizeof allow_pattern, "allow signature mask");
/* 6.72 compiler layout: request in EBX/R14D, thread in R12, target in R14.
 * Measured from kernel-code-06720001.bin; offsets are still discovered.
 * Do not relax the newer signature to make this older ABI match. */
static const unsigned char allow_672[] =
  "\x83\xfb\x2a\x77\x1d\x48\xb8\x36\x10\x00\x00\x7e\x02\x00\x00"
  "\x4c\x0f\xa3\xf0\x0f\x83\x5e\x01\x00\x00\x45\x85\xff\x0f\x84\x75\x01\x00\x00"
  "\x4c\x8b\xad\xa8\xfe\xff\xff\x49\x8b\x45\x08\x48\x8b\x78\x40\xe8\xc4\x3c\x12\x00";
static const char allow_672_mask[] =
  "xxx??xxxxxxxxxxxxxxxx????xxxxx????xxxxxxxxxxxxxxxx????";
_Static_assert(sizeof allow_672_mask == sizeof allow_672, "6.72 allow mask");
/* Some 6.72 hosts boot through an old MiraLoader that NOPs the credential
 * branch at 0x10f892 before PBS runs. That is not a PBS gate: the two gates
 * below are still original. Accept only the exact six-NOP variant here; the
 * candidate checks, acmgr stub and policy target remain fully enforced. */
static const unsigned char allow_672_nop[] =
  "\x83\xfb\x2a\x77\x1d\x48\xb8\x36\x10\x00\x00\x7e\x02\x00\x00"
  "\x4c\x0f\xa3\xf0\x0f\x83\x5e\x01\x00\x00\x45\x85\xff\x90\x90\x90\x90\x90\x90"
  "\x4c\x8b\xad\xa8\xfe\xff\xff\x49\x8b\x45\x08\x48\x8b\x78\x40\xe8\xc4\x3c\x12\x00";
static const char allow_672_nop_mask[] =
  "xxx??xxxxxxxxxxxxxxxx????xxxxxxxxxxxxxxxxxxxxxxxxx????";
_Static_assert(sizeof allow_672_nop == sizeof allow_672, "6.72 NOP allow signature");
_Static_assert(sizeof allow_672_nop_mask == sizeof allow_672_nop, "6.72 NOP allow mask");
static const unsigned char policy_672[] =
  "\x83\xfa\x0b\x41\xbd\x10\x00\x00\x00\x75\x15\x49\x81\xbe\x30\x04\x00\x00\xff\xff\xff\x7f\x76\x08"
  "\x4d\x89\xf4\xe9\x32\x12\x00\x00\x48\x8b\x41\x08\x48\x8b\x78\x40\xe8\x41\x38\x12\x00"
  "\x41\x8b\x8e\xa8\x00\x00\x00\x45\x85\xe4\x75\x68\x83\xbd\xc8\xfe\xff\xff\x0b\x75\x5f\x85\xc0\x74\x5b"
  "\xf7\xc1\x00\x08\x00\x00\x75\x69\x4c\x89\xf7\xe8\xe8\x5b\xf3\xff\xc7\x85\xc8\xfe\xff\xff\x07\x00\x00\x00"
  "\x45\x85\xe4\x0f\x85\x9e\x02\x00\x00";
static const char policy_672_mask[] =
  "xxxxxxxxxx?xxxxxxxxxxxx?xxxx????xxxxxxxxx????xxxxxxxxxxx?xxxxxxxx?xxx?xxxxxxx?xxxx????xxxxxxxxxxxxxxx????";
_Static_assert(sizeof policy_672_mask == sizeof policy_672, "6.72 policy mask");
static const unsigned char policy_pattern[] =
  "\x41\x83\xff\x0b\x41\xbc\x10\x00\x00\x00\x75\x0d\x49\x81\xbe\x30\x04\x00\x00\xff\xff\xff\x7f\x77\x6d"
  "\x48\x8b\x41\x08\x44\x89\xc3\x48\x8b\x78\x40\xe8\x7f\xbf\x04\x00\x41\x8b\x8e\xa8\x00\x00\x00"
  "\x41\x89\xd8\x85\xdb\x75\x5f\x41\x83\xff\x0b\x75\x59\x85\xc0\x74\x55\xf7\xc1\x00\x08\x00\x00\x75\x5d"
  "\x4c\x89\xf7\xe8\x07\x4f\xce\xff\x41\x89\xd8\x41\xbf\x07\x00\x00\x00\x45\x85\xc0\x0f\x85\x37\x02\x00\x00";

static int policy_match(const unsigned char *p) {
  for (unsigned i=0;i<sizeof policy_pattern-1;++i) {
    if ((i>=25 && i<30) || (i>=37 && i<41) || (i>=77 && i<81) || i>=95 ||
        i==11 || i==24 || i==54 || i==60 || i==64 || i==72) continue;
    if (p[i]!=policy_pattern[i]) return 0;
  }
  return p[25]==0xe9 || !memcmp(p+25,policy_pattern+25,5);
}

/* Ungated credential-check pair in the PT_ATTACH path (gates 2 and 3).
 * Both call sites are patched to xor eax,eax + nop×3 so they always return
 * 0, letting PT_ATTACH reach the attachment handler.  Optional: absent on
 * older firmware; size=0 is treated as "skip" by pbs_ps4_gates_arm. */
static const unsigned char check_pair_pattern[] =
  "\x4c\x89\xee\x4c\x89\xf7"            /* mov rsi,r13; mov rdi,r14 */
  "\xe8\x00\x00\x00\x00"                /* call check1 — gate2 patches here */
  "\x85\xc0\x75\x00"                    /* test eax,eax; jne+?? */
  "\x4c\x89\xf7\x4c\x89\xee"            /* mov rdi,r14; mov rsi,r13 */
  "\x4c\x89\xbd\x00\x00\x00\x00"        /* mov [rbp+??],r15 */
  "\xe8\x00\x00\x00\x00"                /* call check2 — gate3 patches here */
  "\x85\xc0\x0f\x84\x00\x00\x00\x00";  /* test eax,eax; je success */
static const char check_pair_mask[] =
  "xxxxxxx????xxx?xxxxxxxxx????x????xxxx????";
_Static_assert(sizeof check_pair_mask == sizeof check_pair_pattern, "check pair mask");

/* PS4 SCE no-debug guard in the PT_ATTACH path (gate 4).
 * Identified by the unique sequence: mov r12d,1 (EPERM); mov rcx,r14;
 * jne error — the branch that fires when proc+0x432 bit 1 is set.
 * Replace it with xor r12d,r12d + NOPs: execution continues to the PID
 * self-check and the error value staged immediately beforehand is cleared. */
static const unsigned char sce_nodebug_pattern[] =
  "\x41\xbc\x01\x00\x00\x00"  /* mov r12d,1 (EPERM code) */
  "\x4c\x89\xf1"              /* mov rcx,r14 */
  "\x0f\x85\x00\x00\x00\x00"  /* jne error — gate4 patches this */
  "\x49\x8b\x55\x00"          /* mov rdx,[r13] */
  "\x8b\x89\xb0\x00\x00\x00"; /* mov ecx,[rcx+0xb0] */
static const char sce_nodebug_mask[] =
  "xxxxxxxxxxx????xxxxxxxxxx";
_Static_assert(sizeof sce_nodebug_mask == sizeof sce_nodebug_pattern,"sce nodebug mask");

/* Authid credential OR-gate in kern_ptrace early path (gate 5).
 * Both SYSCORE and coredump authid checks are OR'd; if neither matches the
 * calling proc's ucred, kern_ptrace returns EPERM before reaching the attach
 * handlers.  Patch the conditional jne to an unconditional jmp so we bypass
 * this credential pre-filter entirely. */
static const unsigned char authid_or_pattern[] =
  "\x44\x09\xeb"                /* or ebx, r13d */
  "\x85\xdb"                     /* test ebx, ebx */
  "\x0f\x85\x00\x00\x00\x00" /* jne success — gate5: becomes jmp */
  "\x41\xbc\x01\x00\x00\x00"; /* mov r12d, 1 (EPERM) */
static const char authid_or_mask[] =
  "xxxxxxx????xxxxxx";
_Static_assert(sizeof authid_or_mask == sizeof authid_or_pattern,"authid or mask");

/* Tie both gate sites to the same credential helper, and the first gate to
 * the access-manager call followed by the thread GS load. Reconstruct the
 * policy bypass from the native conditional branch, never a stored rel32. */
static int candidate(pbs_ps4_layout_read read, void *opaque, uint64_t base,
                      uint64_t text, size_t size, uint64_t a, pbs_ps4_firmware *out) {
  unsigned char buf[0x4000], allow[sizeof allow_pattern-1], stub[16], target_bytes[8];
  uint64_t auth, policy_auth, acmgr=0, bypass=0, policy=0;
  if (!inside(a,text,size,sizeof allow) || read(opaque,a,allow,sizeof allow) ||
      (allow[3]!=0x77 && allow[3]!=0xeb) || (int8_t)allow[4]!=28 ||
      relative(a+53,allow+49,&auth) || !inside(auth,text,size,1)) return -1;
  size_t before=(size_t)(a-text); if (before>0x400) before=0x400;
  if (read(opaque,a-before,buf,before)) return -1;
  unsigned acmgr_count=0;
  static const unsigned char gs[]={0x65,0x4c,0x8b,0x3c,0x25,0,0,0,0,0x49,0x8b,0x7f,0x08};
  for (size_t i=0;i+5+sizeof gs<=before;++i) {
    if (buf[i]!=0xe8 || memcmp(buf+i+5,gs,sizeof gs)) continue;
    uint64_t dest;
    if (relative(a-before+i+5,buf+i+1,&dest) || !inside(dest,text,size,sizeof stub) ||
        read(opaque,dest,stub,sizeof stub)) return -1;
    /* Jailbreak-provided allow stub, not a target to patch. */
    if (!acmgr_stub_size(stub)) return -1;
    acmgr=dest; ++acmgr_count;
  }
  if (acmgr_count!=1) return -1;
  size_t after=size-(size_t)(a-text); if (after>sizeof buf) after=sizeof buf;
  if (read(opaque,a,buf,after)) return -1;
  unsigned policy_count=0;
  for (size_t i=sizeof allow;i+sizeof policy_pattern-1<=after;++i) {
    unsigned char *p=buf+i;
    if (!policy_match(p)) continue;
    if (relative(a+i+41,p+37,&policy_auth) || policy_auth!=auth ||
        relative(a+i+99,p+95,&bypass) || !inside(bypass,text,size,sizeof target_bytes) ||
        read(opaque,bypass,target_bytes,sizeof target_bytes) ||
        memcmp(target_bytes,"\x44\x89\xfa\xe9",4)) return -1;
    int64_t jump=(int64_t)(bypass-(a+i+25+5));
    if (jump<INT32_MIN || jump>INT32_MAX) return -1;
    int32_t encoded=(int32_t)jump;
    if (p[25]==0xe9 && memcmp(p+26,&encoded,4)) return -1;
    policy=a+i+25; ++policy_count;
  }
  if (policy_count!=1 || a<base || policy<base || acmgr<base ||
      policy-base>UINT_MAX || acmgr-base>UINT_MAX || a-base>UINT_MAX-3) return -1;
  memset(out,0,sizeof *out);
  out->name="Runtime-validated ptrace / exported Avcap ABI";
  out->acmgr_offset=(unsigned)(acmgr-base);
  out->acmgr_signature_size=acmgr_stub_size(stub);
  memcpy(out->acmgr_signature,stub,out->acmgr_signature_size);
  out->gates[0].offset=(unsigned)(a+3-base);
  out->gates[0].size=2;
  memcpy(out->gates[0].before,allow+3,2); out->gates[0].before[0]=0x77;
  memcpy(out->gates[0].after,allow+3,2); out->gates[0].after[0]=0xeb;
  out->gates[1].offset=(unsigned)(policy-base); out->gates[1].size=5;
  memcpy(out->gates[1].before,policy_pattern+25,5);
  out->gates[1].after[0]=0xe9;
  int32_t delta=(int32_t)(bypass-(policy+5));
  memcpy(out->gates[1].after+1,&delta,4);
  out->layout_variant=PBS_PS4_LAYOUT_GENERIC;
  out->worker_caps=PBS_PS4_WORKER_CAVE_LEGACY;
  /* Optional: discover ungated PT_ATTACH check pair (gates 2 and 3). */
  {
    static const unsigned char xor_nop[5]={0x31,0xc0,0x90,0x90,0x90};
    unsigned cp_count=0; uint64_t gate2=0,gate3=0;
    for (size_t i=sizeof allow;i+sizeof check_pair_pattern-1<=after;++i) {
      const unsigned char *p=buf+i;
      if (!match(p,check_pair_pattern,check_pair_mask)) continue;
      uint64_t t1,t2;
      if (relative(a+i+11,p+7,&t1)||!inside(t1,text,size,1)||
          relative(a+i+33,p+29,&t2)||!inside(t2,text,size,1)) continue;
      gate2=a+i+6; gate3=a+i+28; ++cp_count;
    }
    if (cp_count==1&&gate2>=base&&gate3>=base&&
        gate2-base<=UINT_MAX&&gate3-base<=UINT_MAX) {
      out->gates[2].offset=(unsigned)(gate2-base); out->gates[2].size=5;
      memcpy(out->gates[2].before,buf+(size_t)(gate2-a),5);
      memcpy(out->gates[2].after,xor_nop,5);
      out->gates[3].offset=(unsigned)(gate3-base); out->gates[3].size=5;
      memcpy(out->gates[3].before,buf+(size_t)(gate3-a),5);
      memcpy(out->gates[3].after,xor_nop,5);
    }
  }
  /* Optional: PS4 SCE no-debug jne guard (gate 4). */
  {
    static const unsigned char clear_eperm[6]={0x45,0x31,0xe4,0x90,0x90,0x90};
    unsigned nd_count=0; uint64_t gate4=0;
    for (size_t i=sizeof allow;i+sizeof sce_nodebug_pattern-1<=after;++i) {
      const unsigned char *p=buf+i;
      if (!match(p,sce_nodebug_pattern,sce_nodebug_mask)) continue;
      uint64_t dest;
      if (relative(a+i+15,p+11,&dest)||!inside(dest,text,size,1)) continue;
      gate4=a+i+9; ++nd_count;
    }
    if (nd_count==1&&gate4>=base&&gate4-base<=UINT_MAX) {
      out->gates[4].offset=(unsigned)(gate4-base); out->gates[4].size=6;
      memcpy(out->gates[4].before,buf+(size_t)(gate4-a),6);
      memcpy(out->gates[4].after,clear_eperm,6);
    }
  }
  /* Optional: authid credential OR-gate (gate 5).
   * Converts "jne success" to "jmp success" so the authid pre-filter never
   * fires EPERM regardless of the calling process's actual authid. */
  {
    unsigned ao_count=0; uint64_t gate5=0;
    for (size_t i=sizeof allow;i+sizeof authid_or_pattern-1<=after;++i) {
      const unsigned char *p=buf+i;
      if (!match(p,authid_or_pattern,authid_or_mask)) continue;
      uint64_t dest;
      if (relative(a+i+11,p+7,&dest)||!inside(dest,text,size,1)) continue;
      gate5=a+i+5; ++ao_count;
    }
    if (ao_count==1&&gate5>=base&&gate5-base<=UINT_MAX) {
      out->gates[5].offset=(unsigned)(gate5-base); out->gates[5].size=6;
      const unsigned char *at=buf+(size_t)(gate5-a);
      memcpy(out->gates[5].before,at,6);
      /* jmp rel32 to same target: rel32_jmp = rel32_jne + 1 (5-byte vs 6-byte encoding) */
      out->gates[5].after[0]=0xe9;
      uint32_t rel32;
      memcpy(&rel32,at+2,4); rel32++;
      memcpy(out->gates[5].after+1,&rel32,4);
      out->gates[5].after[5]=0x90;
    }
  }
  return 0;
}

static int candidate_672(pbs_ps4_layout_read read, void *opaque, uint64_t base,
                        uint64_t text, size_t size, uint64_t a, pbs_ps4_firmware *out) {
  unsigned char allow[sizeof allow_672-1],buf[0x4000],stub[16],target[14];
  uint64_t auth,acmgr=0,policy=0,bypass=0;
  if(!inside(a,text,size,sizeof allow) || read(opaque,a,allow,sizeof allow) ||
     (allow[3]!=0x77 && allow[3]!=0xeb) || allow[4]!=0x1d ||
     relative(a+54,allow+50,&auth) || !inside(auth,text,size,1))return -1;
  size_t before=(size_t)(a-text);if(before>0x400)before=0x400;
  if(read(opaque,a-before,buf,before))return -1;
  static const unsigned char gs[]="\x65\x4c\x8b\x24\x25\x00\x00\x00\x00\xbf\xf8\x00\x00\x00";
  unsigned count=0;
  for(size_t i=0;i+5+sizeof gs-1<=before;i++) {
    if(buf[i]!=0xe8 || memcmp(buf+i+5,gs,sizeof gs-1))continue;
    uint64_t dest;
    if(relative(a-before+i+5,buf+i+1,&dest) || !inside(dest,text,size,sizeof stub) ||
       read(opaque,dest,stub,sizeof stub) || !acmgr_stub_size(stub))return -1;
    acmgr=dest;count++;
  }
  if(count!=1)return -1;
  size_t after=size-(size_t)(a-text);if(after>sizeof buf)after=sizeof buf;
  if(read(opaque,a,buf,after))return -1;
  count=0;
  for(size_t i=sizeof allow;i+sizeof policy_672-1<=after;i++) {
    unsigned char *p=buf+i;int matches=1;
    for(size_t j=0;j<sizeof policy_672-1;j++)
      if((j<32 || j>=37) && policy_672_mask[j]=='x' && p[j]!=policy_672[j]){matches=0;break;}
    if(!matches || (p[32]!=0xe9 && memcmp(p+32,policy_672+32,5)))continue;
    uint64_t policy_auth,common;
    if(relative(a+i+45,p+41,&policy_auth) || policy_auth!=auth ||
       relative(a+i+105,p+101,&bypass) || !inside(bypass,text,size,sizeof target) ||
       read(opaque,bypass,target,sizeof target) ||
       memcmp(target,"\x8b\x85\xc8\xfe\xff\xff\x41\x89\xc7\xe9",10) ||
       relative(bypass+14,target+10,&common) || !inside(common,text,size,1))return -1;
    int64_t jump=(int64_t)(bypass-(a+i+32+5));
    if(jump<INT32_MIN || jump>INT32_MAX)return -1;
    int32_t encoded=(int32_t)jump;
    if(p[32]==0xe9 && memcmp(p+33,&encoded,4))return -1;
    policy=a+i+32;count++;
  }
  if(count!=1 || a<base || policy<base || acmgr<base ||
     a-base>UINT_MAX-3 || policy-base>UINT_MAX || acmgr-base>UINT_MAX)return -1;
  memset(out,0,sizeof *out);
  out->name="PS4 6.72 compiler layout / exported Avcap ABI";
  out->acmgr_offset=(unsigned)(acmgr-base);
  out->acmgr_signature_size=acmgr_stub_size(stub);
  memcpy(out->acmgr_signature,stub,out->acmgr_signature_size);
  out->gates[0].offset=(unsigned)(a+3-base);out->gates[0].size=2;
  memcpy(out->gates[0].before,"\x77\x1d",2);memcpy(out->gates[0].after,"\xeb\x1d",2);
  out->gates[1].offset=(unsigned)(policy-base);out->gates[1].size=5;
  memcpy(out->gates[1].before,policy_672+32,5);out->gates[1].after[0]=0xe9;
  int32_t delta=(int32_t)(bypass-(policy+5));memcpy(out->gates[1].after+1,&delta,4);
  out->layout_variant=PBS_PS4_LAYOUT_672;
  out->worker_caps=PBS_PS4_WORKER_MMAP;
  return 0;
}

typedef struct {
  const unsigned char *pattern;
  const char *mask;
  size_t length;
  pbs_ps4_layout_variant variant;
} pbs_ps4_gate_signature;

static const pbs_ps4_gate_signature gate_signatures[] = {
  {allow_pattern, allow_mask, sizeof allow_pattern-1, PBS_PS4_LAYOUT_GENERIC},
  {allow_672, allow_672_mask, sizeof allow_672-1, PBS_PS4_LAYOUT_672},
  {allow_672_nop, allow_672_nop_mask, sizeof allow_672_nop-1, PBS_PS4_LAYOUT_672},
};

int pbs_ps4_layout_kernel(pbs_ps4_layout_read read, void *opaque,
                          uint64_t base, size_t image_size, pbs_ps4_firmware *out) {
  Elf64_Ehdr eh;
  Elf64_Phdr ph[32];
  if (!read || !out || !base || image_size<sizeof eh || image_size>0x4000000u ||
      base>UINT64_MAX-image_size || read(opaque,base,&eh,sizeof eh) ||
      memcmp(eh.e_ident,"\x7f" "ELF\x02\x01",6) || eh.e_machine!=EM_X86_64 ||
      eh.e_phentsize!=sizeof ph[0] || !eh.e_phnum || eh.e_phnum>32 ||
      eh.e_phoff>image_size || eh.e_phnum*sizeof ph[0]>image_size-eh.e_phoff ||
      read(opaque,base+eh.e_phoff,ph,eh.e_phnum*sizeof ph[0])) return -1;
  uint64_t linked=UINT64_MAX;
  for (unsigned i=0;i<eh.e_phnum;++i)
    if (ph[i].p_type==PT_LOAD && ph[i].p_vaddr<linked) linked=ph[i].p_vaddr;
  if (linked==UINT64_MAX) return -1;
  unsigned matches=0;
  pbs_ps4_firmware found;
  for (unsigned s=0;s<eh.e_phnum;++s) {
    if (ph[s].p_type!=PT_LOAD || !(ph[s].p_flags&PF_X)) continue;
    uint64_t off=ph[s].p_vaddr-linked;
    if (ph[s].p_vaddr<linked || off>=image_size || !ph[s].p_filesz ||
        ph[s].p_filesz>ph[s].p_memsz || ph[s].p_filesz>image_size-off) return -1;
    unsigned char block[4096+sizeof allow_672];
    for (size_t pos=0;pos<ph[s].p_filesz;) {
      size_t count=ph[s].p_filesz-pos; if (count>sizeof block) count=sizeof block;
      if (read(opaque,base+off+pos,block,count)) return -1;
      size_t step=count>4096?4096:count;
      for (size_t i=0;i<step;++i) {
        for (unsigned g=0; g<sizeof gate_signatures/sizeof gate_signatures[0]; ++g) {
          const size_t len=gate_signatures[g].length;
          if (i+len>count ||
              !match(block+i,gate_signatures[g].pattern,gate_signatures[g].mask))
            continue;
          int rc=(gate_signatures[g].variant==PBS_PS4_LAYOUT_672 ? candidate_672 : candidate)(
                       read,opaque,base,base+off,(size_t)ph[s].p_filesz,
                       base+off+pos+i,&found);
          if (rc)
            return -1;
          if (++matches>1) return -1;
        }
      }
      pos+=step;
    }
  }
  if (matches!=1) return -1;
  *out=found;
  return 0;
}

intptr_t pbs_ps4_layout_trap(pbs_ps4_layout_read read, void *opaque, intptr_t anchor) {
  if (!read || anchor<0x10000 || anchor>INTPTR_MAX-0x10000) return 0;
  /* Scan around the named export, not an assumed module-relative location.
   * A run is twenty or more FF25 import stubs plus ten CC padding bytes.
   * Require exactly one run and preserve every import JMP. */
  uint64_t start=((uint64_t)anchor&~UINT64_C(0xfff))-0x10000;
  unsigned char block[4096+16];
  uint64_t previous=0, first=0, result=0;
  unsigned run=0, matches=0;
  for (size_t pos=0;pos<0x20000;pos+=4096) {
    if (read(opaque,start+pos,block,sizeof block)) { run=0; continue; }
    for (unsigned i=0;i<4096;++i) {
      uint64_t at=start+pos+i;
      if (block[i]!=0xff || block[i+1]!=0x25) continue;
      unsigned j=6; for (;j<16 && block[i+j]==0xcc;++j) {}
      if (j!=16) continue;
      uint64_t got, function;
      if (relative(at+6,block+i+2,&got) || got>INT64_MAX-sizeof function ||
          got<0x10000 || read(opaque,got,&function,sizeof function) ||
          function<0x10000 || function>INT64_MAX) { run=0; continue; }
      if (run && at==previous+16) ++run;
      else { first=at+6; run=1; }
      previous=at;
      if (run==PBS_PS4_CALL_SLOTS) { result=first; if (++matches>1) return 0; }
    }
  }
  return matches==1 ? (intptr_t)result : 0;
}
