#ifndef ANYKYTY_WINELIB_LOADING_RENDERER_H
#define ANYKYTY_WINELIB_LOADING_RENDERER_H

#ifdef __cplusplus
extern "C" {
#endif

int         anykyty_loading_open(int width, int height);
int         anykyty_loading_step(int frame);
void        anykyty_loading_close(void);
const char* anykyty_loading_title(void);
const char* anykyty_loading_last_error(void);

#ifdef __cplusplus
}
#endif

#endif
