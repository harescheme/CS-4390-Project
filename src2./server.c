#include <stdio.h>
#include <stdlib.h>
// Is this char oriented instead of byte oriented. Does it matter
// add error handling
// make it work for files > 2 gigs
// make it work for getting n through m bytes.

int main()
{
    // get ptr to FILE
    // get size in order for malloc
    // malloc
    // read file into malloc (+ null terminate)
    // close file and free memory
    
    FILE* fptr;
    fptr = fopen("text.txt","r");

    fseek(fptr, 0L, SEEK_END);
    long fileLength = ftell(fptr);
    rewind(fptr);
    
    char* text = malloc((size_t)(fileLength) + 1);
    
    size_t size = fread(text,1, fileLength, fptr);
    text[size] = '\n';
    
    printf(text);
    fclose(fptr);
    free(text);
    
    return 0;
}
