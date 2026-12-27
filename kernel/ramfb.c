/*
 * ramfb: qemu's simplest display. We say where the picture is in memory, through
 * qemu's fw_cfg device, and qemu keeps showing it.
 */
#include "u.h"
#include "../port/lib.h"
#include "mem.h"
#include "dat.h"
#include "fns.h"

#define	Image	IMAGE
#include <draw.h>
#include <memdraw.h>
#include "screen.h"

#define FWCFG	(VIRTIO + 0x01020000)	/* 0x9020000 */

enum {
	/* registers */
	Sel	= 0x08,
	Dma	= 0x10,

	/* dma control */
	Derr	= 1<<0,
	Dread	= 1<<1,
	Dselect	= 1<<3,
	Dwrite	= 1<<4,

	Kdir	= 0x19,		/* the list of files */
	Nfile	= 128,

	Width	= 1280,
	Height	= 800,
};

typedef struct Fwdma Fwdma;
struct Fwdma
{
	uchar	ctl[4];
	uchar	len[4];
	uchar	addr[8];
};

static void
put4(uchar *p, u32int v)
{
	p[0] = v>>24;
	p[1] = v>>16;
	p[2] = v>>8;
	p[3] = v;
}

static u32int
get4(uchar *p)
{
	return p[0]<<24 | p[1]<<16 | p[2]<<8 | p[3];
}

static void
put8(uchar *p, uvlong v)
{
	put4(p, v>>32);
	put4(p+4, v);
}

static int
fwdma(int key, int op, void *a, int n)
{
	static Fwdma d;		/* does not cross a page: aligned below */
	uchar b[8];
	uvlong pa;
	int i;

	put4(d.ctl, key<<16 | Dselect | op);
	put4(d.len, n);
	put8(d.addr, PADDR(a));
	coherence();

	/* the address of d, big endian; writing the low half starts it */
	pa = PADDR(&d);
	put8(b, pa);
	*(u32int*)(FWCFG+Dma) = *(u32int*)b;
	coherence();
	*(u32int*)(FWCFG+Dma+4) = *(u32int*)(b+4);
	coherence();

	for(i = 0; i < 1000000; i++){
		coherence();
		if((get4(d.ctl) & ~Derr) == 0)
			return get4(d.ctl) == 0 ? 0 : -1;
	}
	return -1;
}

void
blankscreen(int)
{
}

void
ramfbinit(void)
{
	static uchar dir[4+64*Nfile], cfg[28];
	int i, n, key, w, h;
	uchar *e;
	char *p;
	void *fb;

	if(fwdma(Kdir, Dread, dir, sizeof(dir)) < 0)
		return;
	n = get4(dir);
	key = -1;
	for(i = 0; i < n && i < Nfile; i++){
		e = dir+4+64*i;
		if(strcmp((char*)e+8, "etc/ramfb") == 0)
			key = e[4]<<8 | e[5];
	}
	if(key < 0)
		return;		/* no display */

	w = Width;
	h = Height;
	if(p = getconf("vgasize")){
		i = strtol(p, &p, 0);
		if(*p == 'x' && i >= 640 && i <= 3840){
			n = strtol(p+1, nil, 0);
			if(n >= 480 && n <= 2160){
				w = i & ~3;
				h = n;
			}
		}
	}
	if((fb = screeninit(w, h, 32)) == nil){
		print("ramfb: no memory for %dx%d\n", w, h);
		return;
	}
	put8(cfg, PADDR(fb));
	put4(cfg+8, 'X' | 'R'<<8 | '2'<<16 | '4'<<24);
	put4(cfg+12, 0);
	put4(cfg+16, w);
	put4(cfg+20, h);
	put4(cfg+24, w*4);
	if(fwdma(key, Dwrite, cfg, sizeof(cfg)) < 0)
		print("ramfb: qemu refused %dx%d\n", w, h);
	else
		print("ramfb: %dx%d\n", w, h);
}
