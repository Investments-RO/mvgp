#ifndef MGEN1_CACHE_FILE_H
#define MGEN1_CACHE_FILE_H

#include "mgen-cache-stream.h"
#include <stdbool.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static inline bool mgen1_cache_sync(int fd)
{
    int result;
    do { result=fsync(fd); } while(result<0 && errno==EINTR);
    return result==0;
}

static inline bool mgen1_cache_write(const char *path,bool (*write_stream)(FILE *,void *),void *context)
{
    char temporary[PATH_MAX];
    int length=snprintf(temporary,sizeof temporary,"%s.XXXXXX",path);
    if(length<=0 || (size_t)length>=sizeof temporary) {errno=ENAMETOOLONG;return false;}
    char *slash=strrchr(temporary,'/');
    if(slash) *slash=0;
    int directory=open(slash?(*temporary?temporary:"/"):".",O_DIRECTORY|O_RDONLY|O_CLOEXEC);
    if(slash) *slash='/';
    if(directory<0) return false;
    int fd=mkstemp(temporary);
    if(fd<0) {close(directory);return false;}
    FILE *stream=mgen_cache_writer(fd);
    bool ok=stream && write_stream(stream,context) && !ferror(stream);
    if(stream && fclose(stream)) ok=false;
    if(ok) ok=mgen1_cache_sync(fd);
    if(close(fd)) ok=false;
    if(ok) ok=rename(temporary,path)==0;
    if(ok) ok=mgen1_cache_sync(directory);
    else unlink(temporary);
    close(directory);
    return ok;
}

typedef struct {const void *data;size_t size;} Mgen1CacheBytes;

static inline bool mgen1_cache_emit_bytes(FILE *file,void *context)
{
    const Mgen1CacheBytes *bytes=context;
    return fwrite(bytes->data,1,bytes->size,file)==bytes->size;
}

static inline bool mgen1_cache_write_bytes(const char *path,const void *data,size_t size)
{
    Mgen1CacheBytes bytes={data,size};
    return mgen1_cache_write(path,mgen1_cache_emit_bytes,&bytes);
}

#endif
