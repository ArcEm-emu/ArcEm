/* riscos-wimp/ControlPane.c: error reporting for the RISC OS desktop front end
   Copyright (c) 2026 Marc Warne
   Based on riscos-single/ControlPane.c, (c) David Alan Gilbert 1995.
   Part of ArcEm, released under the GNU GPL, see file COPYING for details. */

#include "../armdefs.h"
#include "../arch/archio.h"
#include "../arch/armarc.h"
#include "../arch/ControlPane.h"
#include "../arch/dbugsys.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel.h"
#include "swis.h"

bool ControlPane_Init(ARMul_State *state)
{
  UNUSED_VAR(state);
  return true;
}

void ControlPane_Error(bool fatal,const char *fmt,...)
{
  /* As riscos-single: every error ends the emulator */
  _kernel_oserror err;
  va_list args;
  UNUSED_VAR(fatal);
  err.errnum = 0;
  va_start(args,fmt);
  vsnprintf(err.errmess,sizeof(err.errmess),fmt,args);
  va_end(args);
  log_msg(LOG_ERROR,"%s\n",err.errmess);
  _swix(Wimp_ReportError,_INR(0,2),&err,1,"ArcEm");
  exit(EXIT_FAILURE);
}

void log_msgv(int type, const char *format, va_list ap)
{
  /* !Run sends stderr to null: so the desktop is not scribbled on */
  UNUSED_VAR(type);
  vfprintf(stderr, format, ap);
}
