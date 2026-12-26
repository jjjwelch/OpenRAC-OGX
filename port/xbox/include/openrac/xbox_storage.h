/* Where the original Xbox build keeps the player's files (port/xbox/platform/storage.c). */
#ifndef OPENRAC_XBOX_STORAGE_H
#define OPENRAC_XBOX_STORAGE_H

#ifdef __cplusplus
extern "C" {
#endif

#define OPENRAC_XBOX_SAVE_SLOTS 5

/* The game's save folder's card, T:\memcard, once the player's saves are save games of their own in U:
 * ("Save 1" to "Save 5"; a "Memory Card" of the builds before is split into them first). Nonzero when a
 * save game holds the saves; 0 when none could be made and they go to T:\memcard themselves. */
int openrac_xbox_cards_dir(char* out, unsigned size);

/* For the card library (game/common/lib/mc.c): whether the slots are save games of their own. */
int openrac_xbox_saves_apart(void);
/* The slot's save in its save game; NULL when it has none, or the game has emptied the slot since. */
const char* openrac_xbox_save_path(int slot);
/* Whether the disk has room for a save. */
int openrac_xbox_save_room(void);
/* The game has emptied the slot (a new game begins in it): its save is kept but not shown until
 * openrac_xbox_save_put replaces it. */
void openrac_xbox_save_emptied(int slot);
/* Puts a player's game in the slot's save game, made when new: 0 when it is not one, or cannot be written. */
int openrac_xbox_save_put(int slot, const void* bytes, unsigned size);

#ifdef __cplusplus
}
#endif

#endif
