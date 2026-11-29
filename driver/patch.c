/* SPDX-License-Identifier: MIT */
/* Finds the guarded scheduler callback branch in a NVIDIA host object by its code and replaces it
 * (two bytes). Nothing is keyed to a driver version: the callback, the scheduler writer and the slot
 * they share are derived from the code, and the object is refused when a part is not found once. */
#include "patch.h"
#include "elf_reader.h"
#include <stdio.h>
#include <stdint.h>
#include <string.h>
static int fail(char *e,size_t n,const char *s) { if(e&&n) snprintf(e,n,"%s",s);return -1; }
static uint32_t u32(const unsigned char *p) { return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24; }
static size_t occurrences(const unsigned char *p,size_t n,const unsigned char *s,size_t z) { size_t i,c=0; if(z>n)return 0;for(i=0;i<=n-z;i++)if(!memcmp(p+i,s,z))c++;return c; }
static int relocation(const struct gs_elf *e,size_t section,uint64_t at,struct gs_elf_rela *out,char *err,size_t n) {
 struct gs_elf_rela_iter it;struct gs_elf_rela x;int rc,count=0;gs_elf_rela_begin(&it,section);
 while((rc=gs_elf_rela_next(e,&it,&x,err,n))>0)if(x.offset==at){*out=x;count++;}
 if(rc<0)return -1;
 return count==1?0:fail(err,n,"missing or ambiguous instruction relocation");
}
/* The function that holds offset `at` of .text, with its bytes. */
static int function_at(const struct gs_elf *e,size_t text,uint64_t at,struct gs_elf_sym *out,struct gs_elf_range *range,char *err,size_t n) {
 if(gs_elf_function_at(e,text,at,out,NULL,0)||gs_elf_symbol_range(e,out,range,err,n))return fail(err,n,"the patch site is not inside a function");
 return 0;
}
/* The writer: the one function whose address the installer stores into the callback's slot, and
 * which carries the scheduler-writer instructions. */
static int writer(const struct gs_elf *e,size_t text,uint32_t slot,char *err,size_t n) {
 static const unsigned char lea[]={0x8d,0x88,0x94,0,0,0}, mov[]={0x41,0xb8,0x0b,0,0,0};
 struct gs_elf_rela_iter it;struct gs_elf_rela rel;struct gs_elf_sym w;struct gs_elf_range wr;
 Elf64_Shdr sh;const unsigned char *t;size_t found=0;int rc;
 if(gs_elf_section(e,text,&sh,NULL,err,n))return -1;
 t=e->data+sh.sh_offset;
 gs_elf_rela_begin(&it,text);
 while((rc=gs_elf_rela_next(e,&it,&rel,err,n))>0){
  if(rel.type!=R_X86_64_32S||rel.addend!=0||rel.offset<7||rel.offset>sh.sh_size-4)continue;
  if(memcmp(t+rel.offset-7,"\x48\xc7\x87",3)||u32(t+rel.offset-4)!=slot)continue;
  if(gs_elf_symbol(e,rel.sym,&w,NULL,0)||w.type!=STT_FUNC||w.shndx!=text||gs_elf_symbol_range(e,&w,&wr,NULL,0))continue;
  if(!occurrences(wr.bytes,wr.size,lea,sizeof(lea))||!occurrences(wr.bytes,wr.size,mov,sizeof(mov)))continue;
  if(found&&found!=w.index)return fail(err,n,"more than one scheduler writer is stored at the callback's slot");
  found=w.index;
 }
 if(rc<0)return -1;
 if(!found)return fail(err,n,"installer does not store a scheduler writer at the callback's slot");
 return 0;
}
int gs_patch_inspect(const unsigned char *p,size_t n,struct gs_patch_info *out,char *err,size_t en)
{
 struct gs_elf e;struct gs_elf_sym cb,get;struct gs_elf_range cr,gr;struct gs_elf_rela rel;
 Elf64_Shdr sh;size_t text,i,sig=0,count=0,anchor=0,ac=0;uint32_t slot;
 static const unsigned char prefix[]={0x66,0x83,0x3a,0x0e,0x0f,0x85};
 /* mov $1,%r8d; mov $1,%ecx; mov %r13,%rdi; mov %rax,%rsi; mov $0xd334df00,%edx; mov <slot>(%rax),%rax; call; jmp */
 static const unsigned char args[]={0x41,0xb8,1,0,0,0,0xb9,1,0,0,0,0x4c,0x89,0xef,0x48,0x89,0xc6,0xba,0,0xdf,0x34,0xd3,0x48,0x8b,0x80};
 if(gs_elf_open(p,n,&e,err,en)||gs_elf_section_by_name(&e,".text",&text,&sh,err,en))return -1;
 if(!(sh.sh_flags&SHF_EXECINSTR)||sh.sh_type!=SHT_PROGBITS)return fail(err,en,".text is not executable file-backed code");
 /* Scan the entire text, including already-patched signatures. */
 for(i=0;i+19<=sh.sh_size;i++){const unsigned char *q=p+sh.sh_offset+i;
  if(!memcmp(q,prefix,6)&&q[10]==0xf6&&q[11]==0x87&&q[16]==0x10&&((q[17]==0x75)||(q[17]==0x90&&q[18]==0x90))){sig=i;count++;}}
 if(count!=1)return fail(err,en,"patch site not found or ambiguous (open and GSP objects are not supported)");
 if(function_at(&e,text,sig,&cb,&cr,err,en))return -1;
 if(sig<cb.value||sig-cb.value>cr.size-19)return fail(err,en,"signature outside expected callback");
 i=sig-cb.value;
 if(u32(cr.bytes+i+6)!=0xaf)return fail(err,en,"conditional control-flow mismatch");
 if(cr.bytes[i+17]==0x75&&cr.bytes[i+18]!=0x76)return fail(err,en,"unsupported JNE displacement");
 for(size_t j=i+19;j+39<=cr.size&&j<=i+0xc0;j++)if(!memcmp(cr.bytes+j,args,sizeof(args))&&cr.bytes[j+29]==0xe8&&cr.bytes[j+34]==0xe9){anchor=j;ac++;}
 if(ac!=1||anchor<5||anchor-5!=i+19+0x76||cr.bytes[anchor-5]!=0xe8)return fail(err,en,"disable block instruction/branch anchors mismatch");
 if((int64_t)(anchor+39)+(int32_t)u32(cr.bytes+anchor+35)!=(int64_t)i+19)return fail(err,en,"disable block does not return to fallthrough");
 slot=u32(cr.bytes+anchor+25);
 if(relocation(&e,text,cb.value+anchor-4,&rel,err,en)||rel.type!=R_X86_64_PC32||rel.addend!=-4||gs_elf_symbol(&e,rel.sym,&get,err,en)||get.type!=STT_FUNC||gs_elf_symbol_range(&e,&get,&gr,err,en)||gr.shndx!=text)return fail(err,en,"getter relocation/function mismatch");
 if(relocation(&e,text,cb.value+anchor+30,&rel,err,en)||rel.type!=R_X86_64_PC32||rel.addend!=-4||strcmp(rel.sym_name,"__x86_indirect_thunk_rax"))return fail(err,en,"indirect thunk relocation mismatch");
 if(writer(&e,text,slot,err,en))return -1;
 {struct gs_elf_rela_iter it;int rc;gs_elf_rela_begin(&it,text);
  while((rc=gs_elf_rela_next(&e,&it,&rel,err,en))>0)
   if(rel.offset<=sig+18&&rel.offset+8>sig+17)return fail(err,en,"relocation overlaps patch bytes");
  if(rc<0)return -1;}
 out->offset=(size_t)sh.sh_offset+sig+17;out->function_offset=sig+17-cb.value;out->patched=p[out->offset]==0x90;out->function=cb.name;return 0;
}
int gs_patch_exact_pair(const unsigned char *patched,size_t pn,const unsigned char *stock,size_t sn,size_t site,char *err,size_t en)
{
 if(pn!=sn||site>pn||pn-site<2)
  return fail(err,en,"revert size or patch boundary mismatch");
 if(patched[site]!=0x90||patched[site+1]!=0x90||stock[site]!=0x75||stock[site+1]!=0x76)
  return fail(err,en,"revert requires exact stock JNE and patched NOP bytes");
 if(memcmp(patched,stock,site)||memcmp(patched+site+2,stock+site+2,pn-site-2))
  return fail(err,en,"objects differ outside the exact two-byte patch");
 return 0;
}
int gs_patch_revert_check(const unsigned char *patched,size_t pn,const unsigned char *stock,size_t sn,char *err,size_t en)
{
 struct gs_patch_info a,b;if(gs_patch_inspect(patched,pn,&a,err,en)||gs_patch_inspect(stock,sn,&b,err,en))return -1;
 if(!a.patched||b.patched||pn!=sn||a.offset!=b.offset)return fail(err,en,"revert requires matching patched and stock objects");
 return gs_patch_exact_pair(patched,pn,stock,sn,a.offset,err,en);
}
