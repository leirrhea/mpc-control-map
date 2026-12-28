#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <errno.h>
#include <string.h>
#include <sys/syscall.h>
int main(void){
    const char *p="/run/openmpc-page/t1.raw";
    unlink(p);
    int fd=open(p,O_RDWR|O_CREAT,0644);
    errno=0; int r=ftruncate(fd,4100192);
    printf("ftruncate=%d errno=%d\n",r,errno);
    struct stat st; errno=0; int fr=fstat(fd,&st);
    printf("fstat=%d errno=%d size=%lld\n",fr,errno,(long long)st.st_size);
    errno=0; void *m=mmap(NULL,4100192,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
    printf("mmap=%p errno=%d\n",m,errno);
    errno=0; off_t t=0; int os=lseek(fd,0,SEEK_END);
    printf("lseek end=%d errno=%d\n",os,errno);
    close(fd);
    return 0;
}
