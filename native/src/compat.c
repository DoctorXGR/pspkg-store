// Small libc gaps between what the static SDL2 build expects and what the
// clean-room libc.prx + SDK stubs export on this title toolchain.
//
//  * libiconv: SDL_iconv.c calls these on the libiconv build of SDL2. The app
//    never converts text between encodings (UTF-8 end to end), so a pass-through
//    that copies bytes is enough. Linking our own keeps libiconv.a (and with it
//    nl_langinfo / ___mb_cur_max) out of the binary.
#include <stddef.h>
#include <string.h>

void* libiconv_open(const char* tocode, const char* fromcode) {
    (void)tocode;
    (void)fromcode;
    return (void*)1;
}

int libiconv_close(void* cd) {
    (void)cd;
    return 0;
}

size_t libiconv(void* cd, char** inbuf, size_t* inbytesleft, char** outbuf, size_t* outbytesleft) {
    (void)cd;
    if (!inbuf || !*inbuf) return 0; /* reset request */
    size_t n = *inbytesleft < *outbytesleft ? *inbytesleft : *outbytesleft;
    if (n) {
        memcpy(*outbuf, *inbuf, n);
        *inbuf += n;
        *inbytesleft -= n;
        *outbuf += n;
        *outbytesleft -= n;
    }
    return *inbytesleft ? (size_t)-1 : 0;
}


// SDL's PS5 video backend touches the keyboard / IME system modules during
// video init and event pumping. This title only reads the controller, so they
// are replaced with quiet no-ops for every firmware (no keyboard/IME calls
// are ever made by the app).
int sceKeyboardInit(void) { return 0; }
int sceKeyboardOpen(int a, int b, int c, void* d) { (void)a; (void)b; (void)c; (void)d; return -1; }
int sceKeyboardReadState(int h, void* s) { (void)h; (void)s; return -1; }
int sceKeyboardClose(int h) { (void)h; return 0; }
int sceImeDialogGetStatus(void) { return 0; } /* SCE_IME_DIALOG_STATUS_NONE */
int sceImeDialogInit(const void* p, void* q) { (void)p; (void)q; return -1; }
int sceImeDialogGetResult(void* r) { (void)r; return -1; }
int sceImeDialogTerm(void) { return 0; }