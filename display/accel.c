/*
 * Shadow framebuffer for the QEMU standard VGA.
 *
 * Copyright (C) 2026 Torsten Spaete
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 */

/* GDI does not draw into the adapter's frame buffer any more, it draws into a bitmap in
 * ordinary system memory. Every drawing function of the DDI is hooked, handed straight
 * back to GDI, and the rectangle it touched is then copied over in one go.
 *
 * The reason is one measurement: on this adapter the frame buffer costs 41 MB/s to write
 * and 46 MB/s to read. Mapping it write-combined fixed the writes; reads
 * stay expensive, because that is what write-combining is. Anything GDI does that reads
 * the destination -- scrolling a window, alpha blending, the pointer's save-under -- is
 * therefore still paid at 46 MB/s, and that is the whole of the complaint. A shadow in
 * cached memory turns those reads into ordinary RAM reads and leaves a single linear
 * write towards the adapter.
 *
 * Nothing here accelerates drawing itself. GDI is as fast as it ever was; what changes is
 * the memory it works on.
 */

#include "framebuf.h"

#ifdef QEMU_DEBUGCON
/* Diagnostics for smoothed text and GDI's own drawing. GDI announces nearly every drawing,
 * so the announcements are counted, and one summary line goes out per SUMMARY_TIMER_INTERVAL timer events. Both kinds
 * of line are capped on their own, so a long session cannot fill the disk and neither kind can starve the other. */
#define TEXT_LINE_LIMIT          1000
/* Lines about drawings reported into 3D windows: enough for a few seconds of a game that draws over its picture. */
#define DRAWING_LINE_LIMIT       3000
#define SUMMARY_LINE_LIMIT       2000
#define SUMMARY_TIMER_INTERVAL   50

static ULONG TextLineCount;
static ULONG DrawingLineCount;
static ULONG SummaryLineCount;
static ULONG AnnounceCount;
static ULONG AnnounceWholeSurfaceCount;
static ULONG TimerEventCount;
static ULONG FlushEventCount;
static ULONG PendingCopyCount;
static ULONG PendingWholeScreenCopyCount;
static ULONG HookedFlushCount;
static LONGLONG SummaryStartCounter;
static BOOL SummaryStarted;

static BOOL TextLineAllowed(VOID)
{
   if (TextLineCount >= TEXT_LINE_LIMIT)
   {
      return FALSE;
   }
   TextLineCount++;
   return TRUE;
}

static BOOL DrawingLineAllowed(VOID)
{
   if (DrawingLineCount >= DRAWING_LINE_LIMIT)
   {
      return FALSE;
   }
   DrawingLineCount++;
   return TRUE;
}

static VOID DbgPortRectangle(const RECTL *pRectangle)
{
   DbgPortHex32((unsigned long)pRectangle->left);
   DbgPortString(",");
   DbgPortHex32((unsigned long)pRectangle->top);
   DbgPortString(" - ");
   DbgPortHex32((unsigned long)pRectangle->right);
   DbgPortString(",");
   DbgPortHex32((unsigned long)pRectangle->bottom);
}

static VOID DbgPortCount(const char *label, ULONG value)
{
   DbgPortString(label);
   DbgPortHex32(value);
}

/* Called on every timer event. The elapsed time is in performance counter ticks; the frequency goes out once. */
static VOID DiagnosticSummaryTick(VOID)
{
   LONGLONG nowCounter;
   LONGLONG elapsedTicks;

   EngQueryPerformanceCounter(&nowCounter);
   if (!SummaryStarted)
   {
      LONGLONG counterFrequency;

      EngQueryPerformanceFrequency(&counterFrequency);
      DbgPortLineHex("qemudisp: performance counter frequency (low 32 bits) ", (unsigned long)counterFrequency);
      SummaryStartCounter = nowCounter;
      SummaryStarted = TRUE;
      return;
   }
   if (TimerEventCount % SUMMARY_TIMER_INTERVAL != 0 || SummaryLineCount >= SUMMARY_LINE_LIMIT)
   {
      return;
   }
   SummaryLineCount++;
   elapsedTicks = nowCounter - SummaryStartCounter;
   SummaryStartCounter = nowCounter;

   DbgPortCount("qemudisp: summary ticks=", (ULONG)elapsedTicks);
   DbgPortCount(" timer=", TimerEventCount);
   DbgPortCount(" flushevents=", FlushEventCount);
   DbgPortCount(" announces=", AnnounceCount);
   DbgPortCount(" whole=", AnnounceWholeSurfaceCount);
   DbgPortCount(" pendingcopies=", PendingCopyCount);
   DbgPortCount(" wholescreencopies=", PendingWholeScreenCopyCount);
   DbgPortCount(" hookedflushes=", HookedFlushCount);
   DbgPortPutChar('\n');
}
#endif

/* Which PDEV a SURFOBJ belongs to. SURFOBJ.dhpdev is documented for device-managed
 * surfaces, and ours is a GDI-managed bitmap, so it is looked up here instead of
 * trusted. One entry per display device; XP with two adapters uses two. */
#define SCREEN_SURFACE_SLOTS 4

typedef struct _SCREEN_SURFACE_SLOT
{
   HSURF hsurf;
   PPDEV ppdev;
} SCREEN_SURFACE_SLOT;

static SCREEN_SURFACE_SLOT ScreenSurfaceSlots[SCREEN_SURFACE_SLOTS];

VOID
IntRegisterScreenSurface(HSURF hsurf, PPDEV ppdev)
{
   ULONG slotIndex;

   for (slotIndex = 0; slotIndex < SCREEN_SURFACE_SLOTS; slotIndex++)
   {
      if (ScreenSurfaceSlots[slotIndex].hsurf == NULL)
      {
         ScreenSurfaceSlots[slotIndex].hsurf = hsurf;
         ScreenSurfaceSlots[slotIndex].ppdev = ppdev;
         return;
      }
   }
   DbgPortLine("qemudisp: no free screen surface slot");
}

VOID
IntUnregisterScreenSurface(HSURF hsurf)
{
   ULONG slotIndex;

   for (slotIndex = 0; slotIndex < SCREEN_SURFACE_SLOTS; slotIndex++)
   {
      if (ScreenSurfaceSlots[slotIndex].hsurf == hsurf)
      {
         ScreenSurfaceSlots[slotIndex].hsurf = NULL;
         ScreenSurfaceSlots[slotIndex].ppdev = NULL;
         return;
      }
   }
}

static PPDEV
ScreenDeviceForSurface(SURFOBJ *pso)
{
   ULONG slotIndex;

   if (pso == NULL)
   {
      return NULL;
   }
   for (slotIndex = 0; slotIndex < SCREEN_SURFACE_SLOTS; slotIndex++)
   {
      if (ScreenSurfaceSlots[slotIndex].hsurf == pso->hsurf)
      {
         return ScreenSurfaceSlots[slotIndex].ppdev;
      }
   }
   return NULL;
}

/*
 * IntFlushRectangle
 *
 * Copies one rectangle of the shadow into the adapter's frame buffer. This is the only
 * place in the driver that writes to video memory during normal drawing.
 */

VOID
IntFlushRectangle(PPDEV ppdev, const RECTL *pDirtyRectangle)
{
   RECTL clipped;
   LONG rowIndex;
   ULONG bytesPerRow;
   PBYTE sourceRow;
   PBYTE targetRow;

   if (ppdev == NULL || ppdev->ShadowBits == NULL || ppdev->ScreenPtr == NULL)
   {
      return;
   }
#ifdef QEMU_DEBUGCON
   HookedFlushCount++;
#endif

   clipped = *pDirtyRectangle;
   if (clipped.left < 0)
   {
      clipped.left = 0;
   }
   if (clipped.top < 0)
   {
      clipped.top = 0;
   }
   if (clipped.right > (LONG)ppdev->ScreenWidth)
   {
      clipped.right = (LONG)ppdev->ScreenWidth;
   }
   if (clipped.bottom > (LONG)ppdev->ScreenHeight)
   {
      clipped.bottom = (LONG)ppdev->ScreenHeight;
   }
   if (clipped.right <= clipped.left || clipped.bottom <= clipped.top)
   {
      return;
   }

   bytesPerRow = (ULONG)(clipped.right - clipped.left) * ppdev->BytesPerPixel;
   sourceRow = ppdev->ShadowBits + (ULONG)clipped.top * ppdev->ScreenDelta + (ULONG)clipped.left * ppdev->BytesPerPixel;
   targetRow = (PBYTE)ppdev->ScreenPtr + (ULONG)clipped.top * ppdev->ScreenDelta + (ULONG)clipped.left * ppdev->BytesPerPixel;

   for (rowIndex = clipped.top; rowIndex < clipped.bottom; rowIndex++)
   {
      memcpy(targetRow, sourceRow, bytesPerRow);
      sourceRow += ppdev->ScreenDelta;
      targetRow += ppdev->ScreenDelta;
   }
   /* fvm3dx: the pointer lives in the frame buffer only, so the copy just wiped it there. */
   Fvm3dxPointerAfterFlush(ppdev, &clipped);
}

VOID
IntFlushWholeScreen(PPDEV ppdev)
{
   RECTL wholeScreen;

   if (ppdev == NULL)
   {
      return;
   }
   wholeScreen.left = 0;
   wholeScreen.top = 0;
   wholeScreen.right = (LONG)ppdev->ScreenWidth;
   wholeScreen.bottom = (LONG)ppdev->ScreenHeight;
   IntFlushRectangle(ppdev, &wholeScreen);
}

/*
 * A drawing of GDI's, clipped by pco: copied over like any change, and reported to the fvm3dx device where it reaches a 3D window. Never inlined,
 * so the DEBUGCON build's line names the hook by its return address (objdump -d build-debugcon/qemudisp.dll).
 */
__attribute__((noinline)) VOID
IntFlushDrawing(PPDEV ppdev, CLIPOBJ *pco, const RECTL *pDrawnRectangle)
{
   IntFlushRectangle(ppdev, pDrawnRectangle);
   ULONG reportedParts = Fvm3dxNoteDrawing(ppdev, pco, pDrawnRectangle);
#ifdef QEMU_DEBUGCON
   if (reportedParts > 0 && DrawingLineAllowed())
   {
      const unsigned long noClipObject = 0xFFFFFFFF;
      unsigned long clipComplexity = (pco != NULL) ? pco->iDComplexity : noClipObject;
      void *hookReturnAddress = __builtin_return_address(0);

      DbgPortString("qemudisp: drawing into a 3D window from ");
      DbgPortHex32((unsigned long)(ULONG_PTR)hookReturnAddress);
      DbgPortString(" rectangle ");
      DbgPortRectangle(pDrawnRectangle);
      DbgPortString(" clip ");
      DbgPortHex32(clipComplexity);
      if (pco != NULL)
      {
         DbgPortString(" bounds ");
         DbgPortRectangle(&pco->rclBounds);
      }
      DbgPortCount(" parts ", reportedParts);
      DbgPortPutChar('\n');
   }
#else
   (void)reportedParts;
#endif
}

/*
 * A raster operation's truth table holds one bit for each combination of its inputs: in a ROP3 the destination is bit 0 of the bit's index,
 * the source bit 1 and the pattern bit 2, in a ROP2 (MIX) the destination bit 0 and the pen bit 1. An operation ignores an input when the
 * bits that differ only in it are equal everywhere.
 */
#define ROP3_DESTINATION_EVEN_BITS 0x55
#define ROP3_SOURCE_EVEN_BITS      0x33
#define ROP3_SOURCE_SHIFT          2
#define ROP2_DESTINATION_EVEN_BITS 0x5
#define ROP2_TABLE_MASK            0xF
#define ROP_BYTE_MASK              0xFF
#define ROP_BACKGROUND_SHIFT       8

static BOOL
Rop3IgnoresSourceAndDestination(ULONG rop3)
{
   ULONG destinationOneBits = (rop3 >> 1) & ROP3_DESTINATION_EVEN_BITS;
   ULONG destinationZeroBits = rop3 & ROP3_DESTINATION_EVEN_BITS;
   ULONG sourceOneBits = (rop3 >> ROP3_SOURCE_SHIFT) & ROP3_SOURCE_EVEN_BITS;
   ULONG sourceZeroBits = rop3 & ROP3_SOURCE_EVEN_BITS;
   BOOL ignores = destinationOneBits == destinationZeroBits && sourceOneBits == sourceZeroBits;
   return ignores;
}

/* A MIX holds R2_* values from 1 on, whose truth table is the value less one. */
static BOOL
Rop2IgnoresDestination(ULONG rop2)
{
   ULONG table = (rop2 - 1) & ROP2_TABLE_MASK;
   ULONG destinationOneBits = (table >> 1) & ROP2_DESTINATION_EVEN_BITS;
   ULONG destinationZeroBits = table & ROP2_DESTINATION_EVEN_BITS;
   BOOL ignores = destinationOneBits == destinationZeroBits;
   return ignores;
}

/*
 * A plain fill: no source, no mask, and a result that does not depend on what was there -- how Windows erases a window's background and how a
 * player paints an overlay's colour key. Neither goes to the fvm3dx device: on real hardware the next frame covers the one, the overlay the other.
 */
static BOOL
BitBltIsPlainFill(SURFOBJ *psoSrc, SURFOBJ *psoMask, ROP4 rop4)
{
   if (psoSrc != NULL || psoMask != NULL)
   {
      return FALSE;
   }
   ULONG foreground = rop4 & ROP_BYTE_MASK;
   ULONG background = (rop4 >> ROP_BACKGROUND_SHIFT) & ROP_BYTE_MASK;
   BOOL foregroundFills = Rop3IgnoresSourceAndDestination(foreground);
   BOOL backgroundFills = Rop3IgnoresSourceAndDestination(background);
   BOOL fills = foregroundFills && backgroundFills;
   return fills;
}

/* SRCCOPY as a ROP4, the same for foreground and background. */
#define ROP4_SOURCE_COPY 0xCCCC

/*
 * A plain copy from the screen to the screen is how Windows moves a window's content. Under a 3D window the frame buffer holds what lay there
 * before the window, not its picture, so the copy is no drawing for the fvm3dx device.
 */
static BOOL
BitBltIsScreenCopy(SURFOBJ *psoSrc, SURFOBJ *psoMask, ROP4 rop4)
{
   PPDEV sourceDevice = ScreenDeviceForSurface(psoSrc);
   BOOL copies = sourceDevice != NULL && psoMask == NULL && rop4 == ROP4_SOURCE_COPY;
   return copies;
}

static BOOL
PaintIsPlainFill(MIX mix)
{
   ULONG foreground = mix & ROP_BYTE_MASK;
   ULONG background = (mix >> ROP_BACKGROUND_SHIFT) & ROP_BYTE_MASK;
   BOOL foregroundFills = Rop2IgnoresDestination(foreground);
   BOOL backgroundFills = Rop2IgnoresDestination(background);
   BOOL fills = foregroundFills && backgroundFills;
   return fills;
}

/* The bounding rectangle to copy back. Where the DDI hands one over it is used as it is;
 * where it does not, the clip object bounds it, and without a clip object the operation
 * may touch the whole surface. Over-copying costs write bandwidth, which after the
 * write-combined mapping is the cheap half; under-copying leaves stale pixels on screen. */
static VOID
BoundsFromClipObject(PPDEV ppdev, CLIPOBJ *pco, RECTL *pBoundsOut)
{
   if (pco != NULL)
   {
      *pBoundsOut = pco->rclBounds;
      return;
   }
   pBoundsOut->left = 0;
   pBoundsOut->top = 0;
   pBoundsOut->right = (LONG)ppdev->ScreenWidth;
   pBoundsOut->bottom = (LONG)ppdev->ScreenHeight;
}

static VOID
IntersectRectangle(RECTL *pTarget, const RECTL *pOther)
{
   if (pOther->left > pTarget->left)
   {
      pTarget->left = pOther->left;
   }
   if (pOther->top > pTarget->top)
   {
      pTarget->top = pOther->top;
   }
   if (pOther->right < pTarget->right)
   {
      pTarget->right = pOther->right;
   }
   if (pOther->bottom < pTarget->bottom)
   {
      pTarget->bottom = pOther->bottom;
   }
}

static VOID
UnionRectangle(RECTL *pTarget, const RECTL *pOther)
{
   if (pOther->right <= pOther->left || pOther->bottom <= pOther->top)
   {
      return;
   }
   if (pTarget->right <= pTarget->left || pTarget->bottom <= pTarget->top)
   {
      *pTarget = *pOther;
      return;
   }
   if (pOther->left < pTarget->left)
   {
      pTarget->left = pOther->left;
   }
   if (pOther->top < pTarget->top)
   {
      pTarget->top = pOther->top;
   }
   if (pOther->right > pTarget->right)
   {
      pTarget->right = pOther->right;
   }
   if (pOther->bottom > pTarget->bottom)
   {
      pTarget->bottom = pOther->bottom;
   }
}


/*
 * DrvSynchronizeSurface
 *
 * GDI can draw into the shadow by itself, past every hook: ClearType text still went missing with GCAPS_GRAY16.
 * With HOOK_SYNCHRONIZE, GDI calls here before it touches the surface, with the rectangle it is
 * about to draw on. The drawing has not happened yet, so the rectangle is only noted, and copied over on the next flush
 * or timer event (GCAPS2_SYNCFLUSH, GCAPS2_SYNCTIMER).
 */

VOID APIENTRY
DrvSynchronizeSurface(SURFOBJ *pso, RECTL *prcl, FLONG fl)
{
   PPDEV ppdev = ScreenDeviceForSurface(pso);

   if (ppdev == NULL)
   {
      return;
   }

   if (fl & (DSS_FLUSH_EVENT | DSS_TIMER_EVENT))
   {
#ifdef QEMU_DEBUGCON
      if (fl & DSS_TIMER_EVENT)
      {
         TimerEventCount++;
      }
      if (fl & DSS_FLUSH_EVENT)
      {
         FlushEventCount++;
      }
      if (ppdev->HasPendingDirtyRectangle)
      {
         BOOL wholeScreen = ppdev->PendingDirtyRectangle.left == 0 && ppdev->PendingDirtyRectangle.top == 0 &&
                            ppdev->PendingDirtyRectangle.right == (LONG)ppdev->ScreenWidth && ppdev->PendingDirtyRectangle.bottom == (LONG)ppdev->ScreenHeight;
         PendingCopyCount++;
         if (wholeScreen)
         {
            PendingWholeScreenCopyCount++;
         }
      }
      if (fl & DSS_TIMER_EVENT)
      {
         DiagnosticSummaryTick();
      }
#endif
      if (ppdev->HasPendingDirtyRectangle)
      {
         ppdev->HasPendingDirtyRectangle = FALSE;
         IntFlushRectangle(ppdev, &ppdev->PendingDirtyRectangle);
      }
      return;
   }

#ifdef QEMU_DEBUGCON
   AnnounceCount++;
   if (prcl == NULL)
   {
      AnnounceWholeSurfaceCount++;
   }
#endif

   if (prcl != NULL)
   {
      if (ppdev->HasPendingDirtyRectangle)
      {
         UnionRectangle(&ppdev->PendingDirtyRectangle, prcl);
      }
      else
      {
         ppdev->PendingDirtyRectangle = *prcl;
      }
   }
   else
   {
      ppdev->PendingDirtyRectangle.left = 0;
      ppdev->PendingDirtyRectangle.top = 0;
      ppdev->PendingDirtyRectangle.right = (LONG)ppdev->ScreenWidth;
      ppdev->PendingDirtyRectangle.bottom = (LONG)ppdev->ScreenHeight;
   }
   ppdev->HasPendingDirtyRectangle = TRUE;
}

/*
 * The hooked drawing functions. Each one hands the call straight back to GDI -- which is
 * allowed to do the work on a GDI-managed bitmap and does not call back into the driver --
 * and then copies over what changed.
 */

BOOL APIENTRY
DrvBitBlt(
   SURFOBJ *psoTrg,
   SURFOBJ *psoSrc,
   SURFOBJ *psoMask,
   CLIPOBJ *pco,
   XLATEOBJ *pxlo,
   RECTL *prclTrg,
   POINTL *pptlSrc,
   POINTL *pptlMask,
   BRUSHOBJ *pbo,
   POINTL *pptlBrush,
   ROP4 rop4)
{
   PPDEV ppdev = ScreenDeviceForSurface(psoTrg);
   BOOL drawn = EngBitBlt(psoTrg, psoSrc, psoMask, pco, pxlo, prclTrg, pptlSrc, pptlMask, pbo, pptlBrush, rop4);

   if (drawn && ppdev != NULL && prclTrg != NULL)
   {
      BOOL plainFill = BitBltIsPlainFill(psoSrc, psoMask, rop4);
      BOOL screenCopy = BitBltIsScreenCopy(psoSrc, psoMask, rop4);
      if (plainFill || screenCopy)
      {
         IntFlushRectangle(ppdev, prclTrg);
      }
      else
      {
         IntFlushDrawing(ppdev, pco, prclTrg);
      }
   }
   return drawn;
}

BOOL APIENTRY
DrvCopyBits(
   SURFOBJ *psoDest,
   SURFOBJ *psoSrc,
   CLIPOBJ *pco,
   XLATEOBJ *pxlo,
   RECTL *prclDest,
   POINTL *pptlSrc)
{
   PPDEV ppdev = ScreenDeviceForSurface(psoDest);
   BOOL drawn = EngCopyBits(psoDest, psoSrc, pco, pxlo, prclDest, pptlSrc);

   if (drawn && ppdev != NULL && prclDest != NULL)
   {
      BOOL screenCopy = BitBltIsScreenCopy(psoSrc, NULL, ROP4_SOURCE_COPY);
      if (screenCopy)
      {
         IntFlushRectangle(ppdev, prclDest);
      }
      else
      {
         IntFlushDrawing(ppdev, pco, prclDest);
      }
   }
   return drawn;
}

BOOL APIENTRY
DrvStretchBlt(
   SURFOBJ *psoDest,
   SURFOBJ *psoSrc,
   SURFOBJ *psoMask,
   CLIPOBJ *pco,
   XLATEOBJ *pxlo,
   COLORADJUSTMENT *pca,
   POINTL *pptlHTOrg,
   RECTL *prclDest,
   RECTL *prclSrc,
   POINTL *pptlMask,
   ULONG iMode)
{
   PPDEV ppdev = ScreenDeviceForSurface(psoDest);
   BOOL drawn = EngStretchBlt(psoDest, psoSrc, psoMask, pco, pxlo, pca, pptlHTOrg, prclDest, prclSrc, pptlMask, iMode);

   if (drawn && ppdev != NULL && prclDest != NULL)
   {
      IntFlushDrawing(ppdev, pco, prclDest);
   }
   return drawn;
}

BOOL APIENTRY
DrvStretchBltROP(
   SURFOBJ *psoDest,
   SURFOBJ *psoSrc,
   SURFOBJ *psoMask,
   CLIPOBJ *pco,
   XLATEOBJ *pxlo,
   COLORADJUSTMENT *pca,
   POINTL *pptlHTOrg,
   RECTL *prclDest,
   RECTL *prclSrc,
   POINTL *pptlMask,
   ULONG iMode,
   BRUSHOBJ *pbo,
   DWORD rop4)
{
   PPDEV ppdev = ScreenDeviceForSurface(psoDest);
   BOOL drawn = EngStretchBltROP(psoDest, psoSrc, psoMask, pco, pxlo, pca, pptlHTOrg, prclDest, prclSrc, pptlMask, iMode, pbo, rop4);

   if (drawn && ppdev != NULL && prclDest != NULL)
   {
      IntFlushDrawing(ppdev, pco, prclDest);
   }
   return drawn;
}

BOOL APIENTRY
DrvPlgBlt(
   SURFOBJ *psoTrg,
   SURFOBJ *psoSrc,
   SURFOBJ *psoMsk,
   CLIPOBJ *pco,
   XLATEOBJ *pxlo,
   COLORADJUSTMENT *pca,
   POINTL *pptlBrushOrg,
   POINTFIX *pptfx,
   RECTL *prcl,
   POINTL *pptl,
   ULONG iMode)
{
   PPDEV ppdev = ScreenDeviceForSurface(psoTrg);
   BOOL drawn = EngPlgBlt(psoTrg, psoSrc, psoMsk, pco, pxlo, pca, pptlBrushOrg, pptfx, prcl, pptl, iMode);

   if (drawn && ppdev != NULL)
   {
      /* prcl bounds the source, not the target -- the target is the parallelogram in
       * pptfx. The clip object is what GDI guarantees it stayed inside. */
      RECTL dirtyBounds;
      BoundsFromClipObject(ppdev, pco, &dirtyBounds);
      IntFlushDrawing(ppdev, pco, &dirtyBounds);
   }
   return drawn;
}

BOOL APIENTRY
DrvTextOut(
   SURFOBJ *pso,
   STROBJ *pstro,
   FONTOBJ *pfo,
   CLIPOBJ *pco,
   RECTL *prclExtra,
   RECTL *prclOpaque,
   BRUSHOBJ *pboFore,
   BRUSHOBJ *pboOpaque,
   POINTL *pptlOrg,
   MIX mix)
{
   PPDEV ppdev = ScreenDeviceForSurface(pso);
   BOOL drawn = EngTextOut(pso, pstro, pfo, pco, prclExtra, prclOpaque, pboFore, pboOpaque, pptlOrg, mix);

   if (drawn && ppdev != NULL)
   {
      RECTL dirtyBounds = pstro->rclBkGround;

      if (prclOpaque != NULL)
      {
         UnionRectangle(&dirtyBounds, prclOpaque);
      }
      if (prclExtra != NULL)
      {
         /* An array of underline and strikeout rectangles, ended by an empty one. */
         RECTL *extraRectangle = prclExtra;
         while (extraRectangle->right > extraRectangle->left || extraRectangle->bottom > extraRectangle->top)
         {
            UnionRectangle(&dirtyBounds, extraRectangle);
            extraRectangle++;
         }
      }
      if (pco != NULL)
      {
         IntersectRectangle(&dirtyBounds, &pco->rclBounds);
      }
#ifdef QEMU_DEBUGCON
      if (pfo != NULL && (pfo->flFontType & (FO_GRAY16 | FO_CLEARTYPE_X)) && TextLineAllowed())
      {
         const unsigned long noClipObject = 0xFFFFFFFF;
         unsigned long clipComplexity = (pco != NULL) ? pco->iDComplexity : noClipObject;

         DbgPortString("qemudisp: textout font type=");
         DbgPortHex32(pfo->flFontType);
         DbgPortString(" background ");
         DbgPortRectangle(&pstro->rclBkGround);
         DbgPortString(" clip ");
         DbgPortHex32(clipComplexity);
         if (pco != NULL)
         {
            DbgPortString(" bounds ");
            DbgPortRectangle(&pco->rclBounds);
         }
         DbgPortString(" copied ");
         DbgPortRectangle(&dirtyBounds);
         DbgPortPutChar('\n');
      }
#endif
      IntFlushDrawing(ppdev, pco, &dirtyBounds);
   }
   return drawn;
}

BOOL APIENTRY
DrvPaint(
   SURFOBJ *pso,
   CLIPOBJ *pco,
   BRUSHOBJ *pbo,
   POINTL *pptlBrushOrg,
   MIX mix)
{
   PPDEV ppdev = ScreenDeviceForSurface(pso);
   BOOL drawn = EngPaint(pso, pco, pbo, pptlBrushOrg, mix);

   if (drawn && ppdev != NULL)
   {
      RECTL dirtyBounds;
      BoundsFromClipObject(ppdev, pco, &dirtyBounds);
      BOOL plainFill = PaintIsPlainFill(mix);
      if (plainFill)
      {
         IntFlushRectangle(ppdev, &dirtyBounds);
      }
      else
      {
         IntFlushDrawing(ppdev, pco, &dirtyBounds);
      }
   }
   return drawn;
}

BOOL APIENTRY
DrvLineTo(
   SURFOBJ *pso,
   CLIPOBJ *pco,
   BRUSHOBJ *pbo,
   LONG x1,
   LONG y1,
   LONG x2,
   LONG y2,
   RECTL *prclBounds,
   MIX mix)
{
   PPDEV ppdev = ScreenDeviceForSurface(pso);
   BOOL drawn = EngLineTo(pso, pco, pbo, x1, y1, x2, y2, prclBounds, mix);

   if (drawn && ppdev != NULL && prclBounds != NULL)
   {
      IntFlushDrawing(ppdev, pco, prclBounds);
   }
   return drawn;
}

BOOL APIENTRY
DrvStrokePath(
   SURFOBJ *pso,
   PATHOBJ *ppo,
   CLIPOBJ *pco,
   XFORMOBJ *pxo,
   BRUSHOBJ *pbo,
   POINTL *pptlBrushOrg,
   LINEATTRS *plineattrs,
   MIX mix)
{
   PPDEV ppdev = ScreenDeviceForSurface(pso);
   BOOL drawn = EngStrokePath(pso, ppo, pco, pxo, pbo, pptlBrushOrg, plineattrs, mix);

   if (drawn && ppdev != NULL)
   {
      RECTL dirtyBounds;
      BoundsFromClipObject(ppdev, pco, &dirtyBounds);
      IntFlushDrawing(ppdev, pco, &dirtyBounds);
   }
   return drawn;
}

BOOL APIENTRY
DrvFillPath(
   SURFOBJ *pso,
   PATHOBJ *ppo,
   CLIPOBJ *pco,
   BRUSHOBJ *pbo,
   POINTL *pptlBrushOrg,
   MIX mix,
   FLONG flOptions)
{
   PPDEV ppdev = ScreenDeviceForSurface(pso);
   BOOL drawn = EngFillPath(pso, ppo, pco, pbo, pptlBrushOrg, mix, flOptions);

   if (drawn && ppdev != NULL)
   {
      RECTL dirtyBounds;
      BoundsFromClipObject(ppdev, pco, &dirtyBounds);
      IntFlushDrawing(ppdev, pco, &dirtyBounds);
   }
   return drawn;
}

BOOL APIENTRY
DrvStrokeAndFillPath(
   SURFOBJ *pso,
   PATHOBJ *ppo,
   CLIPOBJ *pco,
   XFORMOBJ *pxo,
   BRUSHOBJ *pboStroke,
   LINEATTRS *plineattrs,
   BRUSHOBJ *pboFill,
   POINTL *pptlBrushOrg,
   MIX mixFill,
   FLONG flOptions)
{
   PPDEV ppdev = ScreenDeviceForSurface(pso);
   BOOL drawn = EngStrokeAndFillPath(pso, ppo, pco, pxo, pboStroke, plineattrs, pboFill, pptlBrushOrg, mixFill, flOptions);

   if (drawn && ppdev != NULL)
   {
      RECTL dirtyBounds;
      BoundsFromClipObject(ppdev, pco, &dirtyBounds);
      IntFlushDrawing(ppdev, pco, &dirtyBounds);
   }
   return drawn;
}

BOOL APIENTRY
DrvTransparentBlt(
   SURFOBJ *psoDst,
   SURFOBJ *psoSrc,
   CLIPOBJ *pco,
   XLATEOBJ *pxlo,
   RECTL *prclDst,
   RECTL *prclSrc,
   ULONG iTransColor,
   ULONG ulReserved)
{
   PPDEV ppdev = ScreenDeviceForSurface(psoDst);
   BOOL drawn = EngTransparentBlt(psoDst, psoSrc, pco, pxlo, prclDst, prclSrc, iTransColor, ulReserved);

   if (drawn && ppdev != NULL && prclDst != NULL)
   {
      IntFlushDrawing(ppdev, pco, prclDst);
   }
   return drawn;
}

BOOL APIENTRY
DrvAlphaBlend(
   SURFOBJ *psoDest,
   SURFOBJ *psoSrc,
   CLIPOBJ *pco,
   XLATEOBJ *pxlo,
   RECTL *prclDest,
   RECTL *prclSrc,
   BLENDOBJ *pBlendObj)
{
   PPDEV ppdev = ScreenDeviceForSurface(psoDest);
   BOOL drawn = EngAlphaBlend(psoDest, psoSrc, pco, pxlo, prclDest, prclSrc, pBlendObj);

   if (drawn && ppdev != NULL && prclDest != NULL)
   {
      IntFlushDrawing(ppdev, pco, prclDest);
   }
   return drawn;
}

BOOL APIENTRY
DrvGradientFill(
   SURFOBJ *psoDest,
   CLIPOBJ *pco,
   XLATEOBJ *pxlo,
   TRIVERTEX *pVertex,
   ULONG nVertex,
   PVOID pMesh,
   ULONG nMesh,
   RECTL *prclExtents,
   POINTL *pptlDitherOrg,
   ULONG ulMode)
{
   PPDEV ppdev = ScreenDeviceForSurface(psoDest);
   BOOL drawn = EngGradientFill(psoDest, pco, pxlo, pVertex, nVertex, pMesh, nMesh, prclExtents, pptlDitherOrg, ulMode);

   if (drawn && ppdev != NULL && prclExtents != NULL)
   {
      IntFlushDrawing(ppdev, pco, prclExtents);
   }
   return drawn;
}
