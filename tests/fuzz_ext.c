#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "ext.h"
typedef struct { const uint8_t *data; size_t size; } input;
static int rd(void *ctx,uint64_t off,void *buf,uint32_t len){input *in=ctx;if(off>in->size||len>in->size-(size_t)off)return -1;memcpy(buf,in->data+(size_t)off,len);return 0;}
static int entry(void *ctx,const char *name,int len,uint32_t ino){(void)ctx;(void)name;(void)len;(void)ino;return 0;}
int LLVMFuzzerTestOneInput(const uint8_t *data,size_t size){
 input in={data,size};ext_fs fs;ext_vol vols[16];uint8_t buf[4096];int i;
 if(size>=4096){(void)ext_scan(rd,&in,512,vols,16);(void)ext_scan(rd,&in,4096,vols,16);}
 if(size<2048||ext_open(&fs,rd,&in))return 0;
 for(i=1;i<=16&&(uint32_t)i<=fs.inodes;i++){ext_inode n;if(!ext_get_inode(&fs,(uint32_t)i,&n)){uint32_t z=n.size>sizeof buf?sizeof buf:(uint32_t)n.size;if(z)(void)ext_pread(&fs,&n,0,buf,z);if(EXT_ISDIR(n.mode))(void)ext_list(&fs,&n,entry,NULL);}}
 ext_close(&fs);return 0;
}
