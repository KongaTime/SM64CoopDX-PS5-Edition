/* No update check on the console (the PC build asks GitHub with libcurl). */
#include "pc/update_checker.h"

bool gUpdateMessage = false;

void show_update_popup(void) {}
void check_for_updates(void) {}
