#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mimalloc.h"
#define FREE (0x1)
#define BLOCK_TYPE (0x2)
#define real_size(b) ((b->size) & ~(FREE | BLOCK_TYPE))
#define is_free(b) ((b->size) & FREE)
#define is_prev_free(b) ((b->size_prev) & FREE)
#define block_type(b) ((b-> size) & BLOCK_TYPE)
typedef struct {
    int v1;
    int v2;
} testeo;


/*void showBlock2(Block* data){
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
}*/

int main(){
	testeo* a = (testeo*)mi_malloc(sizeof(testeo));
	printf("idkbro\n");
    return 0;
}

