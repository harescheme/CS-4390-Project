#include <stdio.h>
#include <stdlib.h>
// Is this char oriented instead of byte oriented. Does it matter
// add error handling
// make it work for files > 2 gigs
// make it work for getting n through m bytes.
// this adds a \n thats not originally in the file (I FIXED IT)

int main()
{
    // get ptr to FILE
    // get size in order for malloc
    // malloc
    // read file into malloc (+ null terminate)
    // close file and free memory
    
    FILE* fptr;
    fptr = fopen("small_file.txt","r");

    fseek(fptr, 0L, SEEK_END);
    long fileLength = ftell(fptr);
    rewind(fptr);
    
    char* text = malloc((size_t)(fileLength) + 1);
    
    size_t size = fread(text,1, fileLength, fptr);
    text[size] = '\0';
    
    //printf(text);
    fclose(fptr);
    
    FILE* f2ptr;
    f2ptr = fopen("download.txt","w"); // should i use append mode?
    fputs(text, f2ptr);

    fclose(f2ptr);
    free(text);
    text = NULL;

    return 0;
}

// gets sent the name of the file the client wants to download.
// gets sent the ip and bind info? for client
// gets sent the section of the file thats wanted to be downloaded.
// sends the file
