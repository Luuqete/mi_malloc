#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mimalloc.h"

typedef struct {
    int v1;
    int v2;
} testeo;

void showBlock2(block* data){
    if(data != NULL){
        printf("size: %li \n",data->size);
        printf("free: %i \n",data->free);
        printf("nextNull: %i \n",data->next == NULL);
        printf("path %p \n",(void*)data);
    } else {
        printf("NULL \n");
    }
}

/*int main(){

    void* a = mi_malloc(4096);
    block* ba = (block*)a-1;

    showBlock2(ba);
    return 0;
}*/