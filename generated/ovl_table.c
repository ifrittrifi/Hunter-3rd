#include <psprecomp/overlay.h>
void ovl_demo_sub_09bfae00_register(void);
void ovl_demo_task_09c57c80_register(void);
void ovl_edit_task_09c57c80_register(void);
void ovl_game_sub_09bfae00_register(void);
void ovl_lobby_task_09c57c80_register(void);
const psp_ovl_desc psp_ovl_table[] = {
  {"demo_sub.ovl",0x09BFAE00u,0x6F00u,0x97BDD0F3u,ovl_demo_sub_09bfae00_register},
  {"demo_task.ovl",0x09C57C80u,0x4980u,0xD0CB717Du,ovl_demo_task_09c57c80_register},
  {"edit_task.ovl",0x09C57C80u,0x13D00u,0xA86F5DF1u,ovl_edit_task_09c57c80_register},
  {"game_sub.ovl",0x09BFAE00u,0x49D00u,0x9AEA0E3Fu,ovl_game_sub_09bfae00_register},
  {"lobby_task.ovl",0x09C57C80u,0x174780u,0xBFDEE220u,ovl_lobby_task_09c57c80_register},
  {0,0,0,0,0}
};
