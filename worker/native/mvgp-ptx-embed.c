#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    if(argc != 3) {
        fprintf(stderr, "Usage: %s INPUT_PTX OUTPUT_C\n", argv[0]);
        return 2;
    }
    FILE *input = fopen(argv[1], "rb");
    if(!input) {
        perror(argv[1]);
        return EXIT_FAILURE;
    }
    FILE *output = fopen(argv[2], "w");
    if(!output) {
        perror(argv[2]);
        fclose(input);
        return EXIT_FAILURE;
    }
    bool ok = fputs("const unsigned char mvgp_average_ptx[] = {\n", output) >= 0;
    unsigned column = 0;
    int byte;
    while(ok && (byte = fgetc(input)) != EOF) {
        ok = fprintf(output, "%d,", byte) >= 0;
        if(++column == 20) {
            ok = ok && fputc('\n', output) != EOF;
            column = 0;
        }
    }
    ok = ok && !ferror(input) && fputs("0};\n", output) >= 0;
    if(fclose(output)) ok = false;
    fclose(input);
    if(ok) return EXIT_SUCCESS;
    fprintf(stderr, "Could not embed %s in %s.\n", argv[1], argv[2]);
    remove(argv[2]);
    return EXIT_FAILURE;
}
