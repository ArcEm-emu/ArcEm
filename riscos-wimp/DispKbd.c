/* riscos-wimp/DispKbd.c
   Copyright (c) 2026 Marc Warne
   Based on riscos-single/DispKbd.c, (c) David Alan Gilbert 1995-1999 and
   Jeffrey Lee 2011.
   Part of ArcEm, released under the GNU GPL, see file COPYING for details. */
/* Display and keyboard interface for the Arc emulator, running as a
   multitasking Wimp task with the guest display in a window.

   Boundary between the emulator core and this front end:
   - run a slice: the core calls Kbd_PollHostKbd() every 12500 emulated
     cycles; once a slice (SLICE_CS centiseconds) has passed, FrontEnd_Poll()
     calls Wimp_Poll until a null event, then returns to the core.
   - get frame: the standard display driver writes 32bpp pixels into a sprite
     (frame_pixels) and marks dirty rows; FrontEnd_Poll() turns those into
     Wimp_ForceRedraw requests and the redraw loop plots the sprite.
   - post input: keys come from the ArcEmKey module (only while the window has
     the input focus); the mouse is mapped from window coordinates to guest
     pixels and sent as relative movement towards that point.

   Known gap: the mouse is steered by the guest's VIDC hardware pointer, so
   software that hides that pointer and reads raw mouse movement gets no
   movement; a relative "capture" mode is not implemented. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

#include "kernel.h"
#include "swis.h"

#define ArcEmKey_GetKey 0x53340

#include "../armdefs.h"
#include "../arch/armarc.h"
#include "../arch/dbugsys.h"
#include "../arch/keyboard.h"
#include "../arch/archio.h"
#include "../dagstandalone.h"
#include "../eventq.h"
#include "../arch/displaydev.h"
#include "../arch/ArcemConfig.h"
#include "../prof.h"
#include "../arch/ControlPane.h"

#define SLICE_CS 2 /* Emulation time between Wimp_Poll calls */

#ifndef PROFILE_ENABLED
const char * const __dynamic_da_name = "ArcEm Heap";
#endif

static int task_handle, window_handle = -1;
static bool has_focus;
static int win_state[9]; /* Wimp_GetWindowState block, kept up to date */

/* Frame sprite: 32bpp, &00BBGGRR */
static int *sprite_area;
static uint32_t *frame_pixels;
static int frame_w, frame_h;
static int xos = 2, yos = 2; /* OS units per guest pixel */
static int dirty_min = INT_MAX, dirty_max = -1;

static int plot_scale[4];
static void *plot_table;

static uint32_t sdd_palette[4096];

static void FrontEnd_Poll(ARMul_State *state);
static void SetWindowSize(void);

/* ------------------------------------------------------------------ */

static bool CreateFrame(int w, int h)
{
  int size = 16 + 44 + w*h*4;
  int *spr;
  free(sprite_area);
  sprite_area = (int *) calloc(1, size);
  if(!sprite_area)
  {
    frame_pixels = NULL;
    frame_w = frame_h = 0;
    return false;
  }
  sprite_area[0] = size;
  sprite_area[1] = 1;
  sprite_area[2] = 16;
  sprite_area[3] = size;
  spr = sprite_area + 4;
  spr[0] = 44 + w*h*4;
  strcpy((char *) (spr+1), "arcem");
  spr[4] = w-1;      /* width in words - 1 */
  spr[5] = h-1;      /* height - 1 */
  spr[6] = 0;        /* first bit used */
  spr[7] = 31;       /* last bit used */
  spr[8] = 44;       /* image offset */
  spr[9] = 44;       /* mask offset (= no mask) */
  spr[10] = (6<<27) | (90<<14) | (90<<1) | 1; /* 32bpp, 90x90 dpi */
  frame_pixels = (uint32_t *) (spr + 11);
  frame_w = w;
  frame_h = h;
  return true;
}

/* Scale factors and colour table for plotting the frame in the current screen mode */
static void UpdatePlotParams(void)
{
  int xeig, yeig, size;
  _swi(OS_ReadModeVariable,_INR(0,1)|_OUT(2),-1,4,&xeig);
  _swi(OS_ReadModeVariable,_INR(0,1)|_OUT(2),-1,5,&yeig);
  plot_scale[0] = xos;
  plot_scale[1] = yos;
  plot_scale[2] = 1<<xeig;
  plot_scale[3] = 1<<yeig;
  free(plot_table);
  plot_table = NULL;
  if(!_swix(ColourTrans_SelectTable,_INR(0,5)|_OUT(4),(6<<27)|(90<<14)|(90<<1)|1,-1,-1,-1,0,0,&size) && size > 0)
  {
    plot_table = malloc(size);
    if(plot_table)
      _swix(ColourTrans_SelectTable,_INR(0,5),(6<<27)|(90<<14)|(90<<1)|1,-1,-1,-1,plot_table,0);
  }
}

/* ------------------------------------------------------------------ */

/* Standard display device, 32bpp, drawing into the frame sprite */

#define SDD_HostColour uint32_t
#define SDD_Name(x) sdd32_##x
static const int SDD_RowsAtOnce = 1;
#define SDD_Row SDD_HostColour *
#define SDD_DisplayDev SDD32_DisplayDev

static SDD_HostColour SDD_Name(Host_GetColour)(ARMul_State *state,uint_fast16_t col)
{
  UNUSED_VAR(state);
  return sdd_palette[col & ~0x1000];
}

static bool SDD_Name(Host_ChangeMode)(ARMul_State *state,int width,int height,int hz);

static inline SDD_Row SDD_Name(Host_BeginRow)(ARMul_State *state,int row,int offset)
{
  UNUSED_VAR(state);
  return frame_pixels + row*frame_w + offset;
}

static inline void SDD_Name(Host_EndRow)(ARMul_State *state,SDD_Row *row)
{
  UNUSED_VAR(state);
  UNUSED_VAR(row);
}

static inline void SDD_Name(Host_BeginUpdate)(ARMul_State *state,SDD_Row *row,unsigned int count)
{
  int r = (*row - frame_pixels) / frame_w;
  UNUSED_VAR(state);
  UNUSED_VAR(count);
  if(r < dirty_min) dirty_min = r;
  if(r > dirty_max) dirty_max = r;
}

static inline void SDD_Name(Host_EndUpdate)(ARMul_State *state,SDD_Row *row)
{
  UNUSED_VAR(state);
  UNUSED_VAR(row);
}

static inline void SDD_Name(Host_SkipPixels)(ARMul_State *state,SDD_Row *row,unsigned int count)
{
  UNUSED_VAR(state);
  (*row) += count;
}

static inline void SDD_Name(Host_WritePixel)(ARMul_State *state,SDD_Row *row,SDD_HostColour pix)
{
  UNUSED_VAR(state);
  *(*row)++ = pix;
}

static inline void SDD_Name(Host_WritePixels)(ARMul_State *state,SDD_Row *row,SDD_HostColour pix,unsigned int count)
{
  UNUSED_VAR(state);
  while(count--) *(*row)++ = pix;
}

static void SDD_Name(Host_PollDisplay)(ARMul_State *state)
{
  /* Frame start; the window is refreshed from FrontEnd_Poll */
  UNUSED_VAR(state);
}

#include "../arch/stddisplaydev.c"

static bool SDD_Name(Host_ChangeMode)(ARMul_State *state,int width,int height,int hz)
{
  UNUSED_VAR(hz);
  /* Same aspect rules as riscos-single: 640x256 gets double-height rows */
  yos = (width >= height*2) ? 4 : 2;
  if(!CreateFrame(width,height))
  {
    ControlPane_Error(false,"Failed to get memory for a %dx%d display",width,height);
    return false;
  }
  HD.Width = width;
  HD.Height = height;
  HD.XScale = 1;
  HD.YScale = 1;
  UpdatePlotParams();
  SetWindowSize();
  return true;
}

/* ------------------------------------------------------------------ */

static void CloseDown(void)
{
  _swix(Wimp_CloseDown,_INR(0,1),task_handle,0x4B534154);
}

static void SetWindowSize(void)
{
  int ext[4];
  ext[0] = 0;
  ext[1] = -frame_h*yos;
  ext[2] = frame_w*xos;
  ext[3] = 0;
  _swix(Wimp_SetExtent,_INR(0,1),window_handle,ext);
  win_state[0] = window_handle;
  _swix(Wimp_GetWindowState,_IN(1),win_state);
  /* Keep the top left corner, show the whole display */
  win_state[3] = win_state[1] + ext[2];
  win_state[2] = win_state[4] + ext[1];
  win_state[5] = 0;
  win_state[6] = 0;
  if(!(win_state[8] & (1<<16)))
    win_state[7] = -1; /* not open yet: open on top, else keep its place in the stack */
  _swix(Wimp_OpenWindow,_IN(1),win_state);
  _swix(Wimp_GetWindowState,_IN(1),win_state);
  _swix(Wimp_ForceRedraw,_INR(0,4),window_handle,ext[0],ext[1],ext[2],ext[3]);
}

bool DisplayDev_Init(ARMul_State *state)
{
  static const int messages[] = {0x400C1 /* Message_ModeChange */, 0x400C7 /* Message_PaletteChange */, 0};
  _kernel_oserror *err;
  int w[22];
  int i, got;

  for(i=0;i<4096;i++)
  {
    uint32_t r = (i & 0xf), g = (i >> 4) & 0xf, b = (i >> 8) & 0xf;
    sdd_palette[i] = (r*0x11) | (g*0x11<<8) | (b*0x11<<16);
  }

  if(_swix(ArcEmKey_GetKey,_OUT(0),&got))
    ControlPane_Error(true,"The ArcEmKey module is not loaded");

  err = _swix(Wimp_Initialise,_INR(0,3)|_OUT(1),350,0x4B534154,"ArcEm",messages,&task_handle);
  if(err)
    ControlPane_Error(true,"%s",err->errmess);
  atexit(CloseDown);

  memset(w,0,sizeof(w));
  w[0] = 200; w[1] = 200; w[2] = 200+1280; w[3] = 200+960; /* visible area */
  w[6] = -1;                                  /* behind: top */
  w[7] = 0x87000002;                          /* moveable, back, close, title */
  w[8] = 0xFF070207;                          /* title fg/bg, work fg, work bg = none (we plot it all) */
  w[9] = 0x000C0103;                          /* scroll colours, title highlight */
  w[10] = 0; w[11] = -960; w[12] = 1280; w[13] = 0; /* extent */
  w[14] = 0x19;                               /* title: text, centred */
  w[15] = 3<<12;                              /* work area: click */
  w[16] = 1;                                  /* Wimp sprite area */
  strcpy((char *) &w[18],"ArcEm");
  err = _swix(Wimp_CreateWindow,_IN(1)|_OUT(0),w,&window_handle);
  if(err)
    ControlPane_Error(true,"%s",err->errmess);

  if(!CreateFrame(640,480))
    return false;
  UpdatePlotParams();
  SetWindowSize();

  return DisplayDev_Set(state,&SDD32_DisplayDev);
}

/* ------------------------------------------------------------------ */

/* Guest pointer (VIDC hardware cursor): 32 pixels wide, 2bpp, colour 0 transparent */
static int cur_x, cur_y, cur_h;

static int CursorHeight(ARMul_State *state)
{
  int h = VIDC.Vert_CursorEnd - VIDC.Vert_CursorStart;
  return (h < 0) ? 0 : (h > 32) ? 32 : h;
}

static void ForceCursorRedraw(void)
{
  if(cur_h)
    _swix(Wimp_ForceRedraw,_INR(0,4),window_handle,cur_x*xos,-(cur_y+cur_h)*yos,(cur_x+32)*xos,-cur_y*yos);
}

static void CursorCheck(ARMul_State *state)
{
  int x, y, h = CursorHeight(state);
  DisplayDev_GetCursorPos(state,&x,&y);
  if(x != cur_x || y != cur_y || h != cur_h)
  {
    ForceCursorRedraw();
    cur_x = x; cur_y = y; cur_h = h;
    ForceCursorRedraw();
  }
}

static void DrawCursor(ARMul_State *state,int ox,int oy)
{
  const ARMword *data = MEMC.PhysRam + ((MEMC.Cinit * 16)/4);
  int c, r, p;
  for(c=1;c<4;c++)
  {
    uint_fast16_t phys = VIDC.CursorPalette[c-1];
    _swix(ColourTrans_SetGCOL,_IN(0)|_INR(3,4),((phys & 0xf)*0x11<<8) | (((phys>>4) & 0xf)*0x11<<16) | (((phys>>8) & 0xf)*0x11<<24),0,0);
    for(r=0;r<cur_h;r++)
      for(p=0;p<32;p++)
        if(((data[r*2+(p>>4)] >> ((p&15)*2)) & 3) == (ARMword) c)
        {
          int x = ox + (cur_x+p)*xos, y = oy - (cur_y+r+1)*yos;
          _swix(OS_Plot,_INR(0,2),4,x,y);
          _swix(OS_Plot,_INR(0,2),96+5,x+xos-1,y+yos-1);
        }
  }
}

static void Redraw(ARMul_State *state,int *block)
{
  int more;
  _swi(Wimp_RedrawWindow,_IN(1)|_OUT(0),block,&more);
  while(more)
  {
    int ox = block[1] - block[5];
    int oy = block[4] - block[6]; /* screen coordinates of the work area's top left */
    if(frame_w)
    {
      _swix(OS_SpriteOp,_INR(0,7),52+512,sprite_area,sprite_area+4,ox,oy-frame_h*yos,0,plot_scale,plot_table);
      DrawCursor(state,ox,oy);
    }
    _swi(Wimp_GetRectangle,_IN(1)|_OUT(0),block,&more);
  }
}

/* Keys and mouse buttons the guest has been told are down, by key number */
static uint32_t guest_down[128/32];

#define IS_DOWN(k) (guest_down[(k)>>5] & (1u<<((k)&31)))

/* Window lost the input focus: release all keys (not mouse buttons) in the guest */
static void ReleaseKeys(ARMul_State *state)
{
  int k;
  for(k=0;k<128;k++)
    if(IS_DOWN(k) && (k < 0x70 || k > 0x72))
    {
      guest_down[k>>5] &= ~(1u<<(k&31));
      keyboard_key_changed_ex(&KBD, k / 16, k % 16, 1);
    }
}

static void FrontEnd_Poll(ARMul_State *state)
{
  int block[64];

  CursorCheck(state);

  if(dirty_max >= 0)
  {
    _swix(Wimp_ForceRedraw,_INR(0,4),window_handle,0,-(dirty_max+1)*yos,frame_w*xos,-dirty_min*yos);
    dirty_min = INT_MAX;
    dirty_max = -1;
  }

  for(;;)
  {
    int event;
    _swi(Wimp_Poll,_INR(0,1)|_OUT(0),(1<<4)|(1<<5),block,&event);
    switch(event)
    {
      case 0: /* Null: back to the emulator */
        return;
      case 1: /* Redraw_Window_Request */
        Redraw(state,block);
        break;
      case 2: /* Open_Window_Request */
        _swix(Wimp_OpenWindow,_IN(1),block);
        _swix(Wimp_GetWindowState,_IN(1),win_state);
        break;
      case 3: /* Close_Window_Request */
        exit(0);
      case 6: /* Mouse_Click: take the input focus */
        if(block[3] == window_handle)
          _swix(Wimp_SetCaretPosition,_INR(0,5),window_handle,-1,0,0,1<<25,-1);
        break;
      case 8: /* Key_Pressed: swallowed, keys reach the guest via ArcEmKey */
        break;
      case 11: /* Lose_Caret */
        if(block[0] == window_handle)
        {
          has_focus = false;
          ReleaseKeys(state);
        }
        break;
      case 12: /* Gain_Caret */
        if(block[0] == window_handle)
          has_focus = true;
        break;
      case 17:
      case 18: /* User_Message */
        if(block[4] == 0) /* Message_Quit */
          exit(0);
        if(block[4] == 0x400C1 || block[4] == 0x400C7)
          UpdatePlotParams();
        break;
    }
  }
}

/* ------------------------------------------------------------------ */

static int ptr[5]; /* Wimp_GetPointerInfo */

static void Mouse(ARMul_State *state)
{
  /* Move the guest pointer towards the host pointer. The guest only sees
     relative counts, so steer by its VIDC cursor position and wait for that
     to move before sending more, so it does not overshoot. */
  static int sent_cx = INT_MIN, sent_cy, waits;
  int cx, cy, gx, gy, dx, dy;

  if(ptr[3] != window_handle || ptr[4] != -1 || !frame_w || !CursorHeight(state))
    return; /* not over the work area, or the guest has no pointer to steer by */
  gx = (ptr[0] - (win_state[1] - win_state[5])) / xos;
  gy = ((win_state[4] - win_state[6]) - ptr[1]) / yos;
  DisplayDev_GetCursorPos(state,&cx,&cy);
  {
    /* The guest's active point is not visible to us; use the image's first
       non-transparent pixel, which is the tip of the standard arrow */
    const ARMword *data = MEMC.PhysRam + ((MEMC.Cinit * 16)/4);
    int r, p, h = CursorHeight(state);
    for(r=0;r<h;r++)
      if(data[r*2] | data[r*2+1])
      {
        for(p=0;!((data[r*2+(p>>4)] >> ((p&15)*2)) & 3);p++) {}
        cx += p;
        cy += r;
        break;
      }
  }
  dx = gx - cx;
  dy = cy - gy; /* Arc mouse Y counts upwards */
  if((dx || dy) && ((cx != sent_cx) || (cy != sent_cy) || (++waits > 8)))
  {
    if(dx > 63) dx = 63;
    if(dx < -63) dx = -63;
    if(dy > 63) dy = 63;
    if(dy < -63) dy = -63;
    KBD.MouseXCount = dx & 127;
    KBD.MouseYCount = dy & 127;
    sent_cx = cx;
    sent_cy = cy;
    waits = 0;
  }
}

int Kbd_PollHostKbd(ARMul_State *state)
{
  static int last_poll;
  int now, got, key, transition;

  now = _swi(OS_ReadMonotonicTime,_RETURN(0));
  if(now - last_poll >= SLICE_CS)
  {
    FrontEnd_Poll(state);
    last_poll = _swi(OS_ReadMonotonicTime,_RETURN(0));
  }

  _swi(Wimp_GetPointerInfo,_IN(1),ptr);

  /* Key transitions from ArcEmKey (buffered, so short clicks are not lost).
     Presses go to the guest while the window has the input focus (mouse
     buttons: while over its work area); a release goes to the guest whenever
     the guest has the key down. */
  while(!_swix(ArcEmKey_GetKey,_OUTR(0,2),&got,&transition,&key) && got)
  {
    uint32_t bit;
    if(key < 0 || key >= 128)
      continue;
    bit = 1u<<(key&31);
    if(transition)
    {
      bool over = (ptr[3] == window_handle) && (ptr[4] == -1);
      if(IS_DOWN(key) || !((key >= 0x70 && key <= 0x72) ? over : has_focus))
        continue;
      guest_down[key>>5] |= bit;
    }
    else
    {
      if(!IS_DOWN(key))
        continue;
      guest_down[key>>5] &= ~bit;
    }
    keyboard_key_changed_ex(&KBD, key / 16, key % 16, !transition);
    break; /* one per call, as riscos-single */
  }

  Mouse(state);
  return 0;
}

/*-----------------------------------------------------------------------------*/

#ifdef USE_FAKEMAIN
int fakemain(int argc,char *argv[]);

int fakemain(int argc,char *argv[])
#else
int main(int argc, char *argv[])
#endif
{
  Prof_Init();

  return dagstandalone(argc, argv);
}
