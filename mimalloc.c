#include <unistd.h>
#include "./mimalloc.h"


void* mi_malloc(int size){
    void* toRet = sbrk(size);

    if(toRet<0){
        return NULL;
    }
    return toRet;

}

void free(void* pionter){
    //Do nothing
}