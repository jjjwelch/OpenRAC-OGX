/* Where the original Xbox build keeps the player's files (port/xbox/platform/storage.c). */
#ifndef OPENRAC_XBOX_STORAGE_H
#define OPENRAC_XBOX_STORAGE_H

#ifdef __cplusplus
extern "C" {
#endif

/* The memory cards' folder: the title's "Memory Card" save game in U: (made when new). Nonzero
 * when that is it; 0 when no save game could be made and the cards go to T:\memcard. */
int openrac_xbox_cards_dir(char* out, unsigned size);

#ifdef __cplusplus
}
#endif

#endif
