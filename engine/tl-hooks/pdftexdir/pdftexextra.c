/* pdftexextra.c: Hand-coded routines for pdfTeX.

   This file is public domain.  */

#define	EXTERN /* Instantiate data from pdftexd.h here.  */
#define DLLPROC dllpdftexmain

/* This file defines TeX and pdfTeX.  */
#include <pdftexd.h>

/* Hand-coded routines for TeX or Metafont in C.  */
#undef getfilesize
#undef getfilemoddate
#undef getmd5sum
#undef getfiledump
#ifndef WIN32
extern void texeditor_vfs_set_exec_args(int ac, char **av);
#define main texeditor_web2c_orig_main
#endif
#include <lib/texmfmp.c>
#ifndef WIN32
#undef main
int main(int ac, string *av)
{
    texeditor_vfs_set_exec_args(ac, av);
    return texeditor_web2c_orig_main(ac, av);
}
#endif
