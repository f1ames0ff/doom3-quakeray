#ifndef __QRAY_MAIN_MENU_H__
#define __QRAY_MAIN_MENU_H__

class idUserInterface;
class idUserInterfaceLocal;

void QrayMainMenu_PatchGui( idUserInterfaceLocal *gui );
void QrayMainMenu_SyncVars( idUserInterface *gui );
bool QrayMainMenu_HandleVideoCommand( idUserInterface *gui, const char *vcmd );

#endif // __QRAY_MAIN_MENU_H__
