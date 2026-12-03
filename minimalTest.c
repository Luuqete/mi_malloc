#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include "mimalloc.h"
#define FREE (0x1)
#define BLOCK_TYPE (0x2)
#define real_size(b) ((b->size) & ~(FREE | BLOCK_TYPE))
#define is_free(b) ((b->size) & FREE)
#define is_prev_free(b) ((b->size_prev) & FREE)
#define block_type(b) ((b-> size) & BLOCK_TYPE)
typedef struct {
    long v1;
    long v2;
} testeo;

//char bitmap[32];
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
	//testeo* a = (testeo*)mi_malloc(sizeof(testeo));
//	bitmap[2] = 2; //Position 17 is not free (in tehory)
	//int number = 77; //000...0111
	
	/*for(int i = (sizeof(int)*8)-1; i >=0  ; i--){
		int val = (number & (1 << i));
		printf("val: %i\n",val);
	}*/
	//printf("%li\n",sizeof(testeo));
	testeo* a =(testeo*)mi_malloc(sizeof(testeo));
	a->v1 = 100;
	a->v2 = 110;
	printf("a%li %li \n",a->v1,a->v2);
	testeo* b =(testeo*)mi_malloc(sizeof(testeo));
	b->v1 = 200;
	b->v2 = 210;
	printf("b%li %li \n",b->v1,b->v2);
	
	printf("a%li %li \n",a->v1,a->v2);
	printf("b%li %li \n",b->v1,b->v2);
	mi_free(a);
	mi_free(b);
	for(int i = 0; i<10;i++){
		mi_malloc(16);
	}
	testeo* c = mi_malloc(sizeof(testeo));
	printf("Adir %p, Bdir %p \n",a,b);
	printf("C is A %i\n",c == a);
	
    return 0;
}

