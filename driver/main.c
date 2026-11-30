/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include "ada.h"
#include "modcheck.h"
#include "patch.h"
#include "safe_output.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
static int load(const char *path,unsigned char **data,size_t *size,char *err,size_t n)
{
 int fd=open(path,O_RDONLY|O_CLOEXEC|O_NONBLOCK);struct stat st;size_t done=0;unsigned char *p;
 if(fd<0){snprintf(err,n,"%s: %s",path,strerror(errno));return -1;}
 if(fstat(fd,&st)||!S_ISREG(st.st_mode)||st.st_size<=0||(uintmax_t)st.st_size>SIZE_MAX){snprintf(err,n,"%s: not a nonempty regular input file",path);close(fd);return -1;}
 *size=(size_t)st.st_size;p=malloc(*size);if(!p){snprintf(err,n,"input allocation failed");close(fd);return -1;}
 while(done<*size){ssize_t got=read(fd,p+done,*size-done);if(got<0&&errno==EINTR)continue;if(got<=0){snprintf(err,n,"%s: incomplete read",path);free(p);close(fd);return -1;}done+=(size_t)got;}
 {unsigned char extra;ssize_t got;do {got=read(fd,&extra,1);}while(got<0&&errno==EINTR);if(got!=0){snprintf(err,n,"input changed size during read");free(p);close(fd);return -1;}}
 if(close(fd)){snprintf(err,n,"input close failed");free(p);return -1;}*data=p;return 0;
}
static void ada_report(const struct gs_ada_found *f,const char *input,const char *output)
{
 printf("revision=%s\npatched=%d\ninput_sha256=%s\noutput_sha256=%s\nfile_offset=0x%zx\n",f->row->name,f->state,input,output,f->site);
 if(f->vf_count)
  printf("vf_count=%u\n",f->vf_count);
 if(f->function)
  printf("function=%s\nfunction_offset=0x%zx\n",f->function,f->function_offset);
}
static void usage(FILE *f){fputs("Usage: geforce-sriov-patch inspect INPUT\n       geforce-sriov-patch apply INPUT NEWOUTPUT\n       geforce-sriov-patch revert PATCHED STOCK NEWOUTPUT\n       geforce-sriov-patch ada list|inspect INPUT [--row NAME]|apply INPUT NEWOUTPUT [--row NAME [--vf-count N]]\n       geforce-sriov-patch abi-check --core CORE.ko --module MOD.ko [--module MOD2.ko ...] [--kernel-symvers Module.symvers] [--vermagic STRING]\n",f);}
int main(int argc,char **argv)
{
 unsigned char *p=NULL,*stock=NULL;size_t n=0,sn=0,i;struct gs_patch_info info;struct gs_ada_found found;const struct gs_ada_revision *r;char err[512]={0},input_hash[65],output_hash[65];int rc=1,w,created=0;
 if(argc==2&&(!strcmp(argv[1],"--help")||!strcmp(argv[1],"-h"))){usage(stdout);rc=0;goto end;}
 if(argc==2&&!strcmp(argv[1],"--version")){puts("geforce-sriov-patch 0.5.1");rc=0;goto end;}
 if(argc>=2&&!strcmp(argv[1],"abi-check"))return gs_modcheck(argc-2,argv+2);
 if(argc>=2&&!strcmp(argv[1],"ada")){
  const char *row=NULL;unsigned vfs=0;int k,npos=0,isapply=argc>=3&&!strcmp(argv[2],"apply"),isinspect=argc>=3&&!strcmp(argv[2],"inspect");
  if(argc==3&&!strcmp(argv[2],"list")){
   for(i=0;i<gs_ada_revision_count();i++){r=gs_ada_revision_at(i);printf("%s: %s\n",r->name,r->artifact);}
   rc=0;goto end;
  }
  /* positionals (INPUT [NEWOUTPUT]) then the options --row NAME (one named revision, outside the chain) and --vf-count N (with a
     Blackwell row) */
  if(!isapply&&!isinspect){usage(stderr);return 2;}
  for(k=3;k<argc;k++){
   if(!strcmp(argv[k],"--row")&&k+1<argc&&!row)row=argv[++k];
   else if(!strcmp(argv[k],"--vf-count")&&k+1<argc&&!vfs){char *end;unsigned long v=strtoul(argv[++k],&end,10);if(*end||!argv[k][0]||v<1||v>GS_BW_VF_MAX){snprintf(err,sizeof(err),"--vf-count must be 1 to %d",GS_BW_VF_MAX);rc=2;goto end;}vfs=(unsigned)v;}
   else if(argv[k][0]=='-'&&argv[k][1]=='-'){usage(stderr);return 2;}
   else npos++;
  }
  if(npos!=(isapply?2:1)||(vfs&&!row)){usage(stderr);return 2;}
  {int input=3;while(argv[input][0]=='-'&&argv[input][1]=='-')input+=2;
   int outi=input+1;while(isapply&&argv[outi][0]=='-'&&argv[outi][1]=='-')outi+=2;
   if(load(argv[input],&p,&n,err,sizeof(err)))goto end;
   if(row?gs_ada_admit_row(row,p,n,isapply?GS_ADA_FORWARD:GS_ADA_ANY,&found,err,sizeof(err)):gs_ada_admit(p,n,isapply?GS_ADA_FORWARD:GS_ADA_ANY,&found,err,sizeof(err))){rc=3;goto end;}
   gs_sha256(p,n,SIZE_MAX,input_hash);memcpy(output_hash,input_hash,sizeof(output_hash));
   if(isinspect){ada_report(&found,input_hash,output_hash);rc=0;goto end;}
   if(vfs&&gs_ada_set_vf_count(&found,vfs,err,sizeof(err))){rc=3;goto end;}
   if(gs_ada_edit(&found,p,n,err,sizeof(err))){rc=3;goto end;}
   gs_sha256(p,n,SIZE_MAX,output_hash);
   w=gs_write_new_output(argv[outi],p,n,err,sizeof(err));
   if(w<0)goto end;
   ada_report(&found,input_hash,output_hash);
   goto written;}
 }
 if(!((argc==3&&!strcmp(argv[1],"inspect"))||(argc==4&&!strcmp(argv[1],"apply"))||(argc==5&&!strcmp(argv[1],"revert")))){usage(stderr);return 2;}
 if(load(argv[2],&p,&n,err,sizeof(err)))goto end;
 if(gs_patch_inspect(p,n,&info,err,sizeof(err))){rc=3;goto end;}
 gs_sha256(p,n,SIZE_MAX,input_hash);memcpy(output_hash,input_hash,sizeof(output_hash));
 if(!strcmp(argv[1],"apply")){
  if(info.patched){snprintf(err,sizeof(err),"anchor scheduler.state: already patched");rc=3;goto end;}
  p[info.offset]=0x90;p[info.offset+1]=0x90;gs_sha256(p,n,SIZE_MAX,output_hash);info.patched=1;
 }else if(!strcmp(argv[1],"revert")){
  if(load(argv[3],&stock,&sn,err,sizeof(err)))goto end;
  if(gs_patch_revert_check(p,n,stock,sn,err,sizeof(err))){rc=3;goto end;}
  gs_sha256(stock,sn,SIZE_MAX,output_hash);info.patched=0;
 }
 printf("revision=scheduler\npatched=%d\ninput_sha256=%s\noutput_sha256=%s\nfunction=%s\nfunction_offset=0x%zx\nfile_offset=0x%zx\n",info.patched,input_hash,output_hash,info.function,info.function_offset,info.offset);
 if(!strcmp(argv[1],"inspect")){rc=0;goto end;}
 w=!strcmp(argv[1],"apply")?gs_write_new_output(argv[3],p,n,err,sizeof(err)):gs_write_new_output(argv[4],stock,sn,err,sizeof(err));
written:
 if(w<0)goto end;
 created=1;
 if(w==GS_OUTPUT_DIR_UNSYNCED)fprintf(stderr,"warning: %s\n",err);
 puts(strcmp(argv[1],"ada")?"Created new output only. Rebuild NVIDIA module separately; no installation or loading performed.":"Created new output only; no installation or loading performed.");rc=0;
end:
 if(!rc&&(fflush(stdout)||ferror(stdout))){
  snprintf(err,sizeof(err),"stdout write failed%s",created?" (output file was already created)":"");
  rc=1;
 }
 if(rc)fprintf(stderr,"geforce-sriov-patch: %s\n",err);
 free(p);free(stock);return rc;
}
