#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mimalloc.h"

typedef struct {
    int v1;
    int v2;
} testeo;

void showBlock2(Block* data){
    if(data != NULL){
        printf("size: %li \n",data->size);
        printf("free: %i \n",data->free);
        printf("isSbrkBlock %i\n",data->isSbrkBlock);
        printf("nextNull: %i \n",data->next == NULL);
        printf("prevNull: %i \n",data->prev == NULL);
        printf("path %p \n",(void*)data);
    } else {
        printf("NULL \n");
    }
}
/*
int main(){

    void* a = mi_malloc(4096);
    Block* ba = (Block*)a-1;

    showBlock2(ba);
    mi_free(a);
    printf("Try to acces to A\n");
    printf("%p\n",ba);
    printf("%d\n", *(int *)ba);
    return 0;
}
*/
