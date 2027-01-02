/* host/include/kostool/vmu.h */
#ifndef KOSTOOL_VMU_H
#define KOSTOOL_VMU_H

#include "context.h"

/*
 * Work on a VMU that sits in a controller of the connected Dreamcast.
 *
 * `action` is "list", "backup", "install" or "restore".  `path` is the card
 * image or the game, unused for "list".  `slot` is the controller port and the
 * slot in the controller: "A1" to "D2".  An install replaces the game that is on
 * the card.  Returns 0 on success.
 */
int vmu_command(kostool_context_t *ctx, const char *action, const char *path, const char *slot);

#endif /* KOSTOOL_VMU_H */
