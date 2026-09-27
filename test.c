#include <stdio.h>
#include "mimalloc.h"

typedef struct test{
    int v1;
    int v2;
} testeo;

void showTest(testeo* t){
    printf("v1 %i \n",t->v1);
    printf("v2 %i \n",t->v2);
}

int main(){
    testeo* testPointer = mi_malloc(sizeof(struct test));
    if(testPointer == NULL){
        printf("Error\n");
        return 1;
    }
    testPointer->v1 = 3;
    testPointer->v2 = 6;
    
    showTest(testPointer);


    return 0;
}