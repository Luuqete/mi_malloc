#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mimalloc.h"

typedef struct {
    int v1;
    int v2;
} testeo;

/*int main(){

    testeo* uno = mi_malloc(sizeof(testeo));
    testeo* dos = mi_malloc(sizeof(testeo));
    mi_free(uno);
    mi_free(dos);
    uno = mi_malloc(sizeof(testeo));

    for(int i = 50; i>0;i--){
        void* p = mi_malloc(i);
        if(i%2==0){
            mi_free(p);
        }
    }

    return 0;
}*/