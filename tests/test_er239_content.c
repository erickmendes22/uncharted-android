#include <assert.h>
#include <unistd.h>
#include "../src/runtime_content.c"
static char folder[]="/tmp/er239-XXXXXX";
static int mounted;
int runtime_file_translate(const char *path,char *out,size_t size){
    assert(!strcmp(path,"/app0/addcont"));
    snprintf(out,size,"%s",folder);return 0;
}
int runtime_file_mount_mode(const char *name,const char *host,int ro){
    assert(!strcmp(name,"/addcont00")&&ro&&strstr(host,"DLC0000000000001"));
    mounted=1;return 0;
}
void runtime_file_unmount(const char *name){assert(!strcmp(name,"/addcont00"));mounted=0;}
int main(void){
    assert(mkdtemp(folder));
    setenv("BB_ELDEN_SAVE_100","0",1);
    char path[256];
    for(int i=3;i>=1;--i){
        sprintf(path,"%s/DLC%013d",folder,i);assert(!mkdir(path,0700));
        if(i==3){strcat(path,"/.er-incomplete");fclose(fopen(path,"w"));sprintf(path,"%s/DLC%013d",folder,i);}
        strcat(path,"/sce_sys");assert(!mkdir(path,0700));
        strcat(path,"/param.sfo");FILE* f=fopen(path,"w");fputs("example",f);fclose(f);
    }
    unsigned char init[32]={0},boot[40];
    runtime_content_configure((uint32_t[]){3,2,0,0,0});
    assert(!module_load(0xb4)&&!content_init(init,boot));
    uint32_t n;Addon a[3]={0};char guest[16];
    assert(!addon_list(0,NULL,0,&n)&&n==2);
    assert(!addon_list(0,a,1,&n)&&n==1&&a[0].status==4&&a[1].status==0);
    assert(addon_info(0,"MISSING",a)!=0);
    assert(!addon_mount(0,a[0].label,guest)&&mounted);
    assert(addon_unmount("/app0")!=0&&mounted);
    assert(!addon_unmount(guest)&&!mounted);
    for(int i=1;i<=3;i++){
        sprintf(path,"%s/DLC%013d/sce_sys/param.sfo",folder,i);unlink(path);
        sprintf(path,"%s/DLC%013d/sce_sys",folder,i);rmdir(path);
        sprintf(path,"%s/DLC%013d/.er-incomplete",folder,i);unlink(path);
        sprintf(path,"%s/DLC%013d",folder,i);rmdir(path);
    }
    assert(!rmdir(folder));
    puts("PASS DLC discovery, capacity, order, read-only mount and unmount");
}
