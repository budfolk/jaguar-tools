/* jaguar.h for jagc: a few hardware registers of the Atari Jaguar as seen by the 68000. Written for this project;
   addresses from the Jaguar Technical Reference Manual. Write 32-bit registers of Tom and Jerry with a move, never
   with clr (the 68000 reads before it clears). */
#ifndef JAG_JAGUAR_H
#define JAG_JAGUAR_H
#include <stdint.h>
#define JAG_REG16(a) (*(volatile uint16_t *)(a))
#define JAG_REG32(a) (*(volatile uint32_t *)(a))
#define MEMCON1   JAG_REG16(0xF00000)
#define HC        JAG_REG16(0xF00004)   /* horizontal count */
#define VC        JAG_REG16(0xF00006)   /* vertical count (half lines) */
#define OLP       JAG_REG32(0xF00020)   /* object list pointer (write with the words swapped) */
#define VMODE     JAG_REG16(0xF00028)
#define BG        JAG_REG16(0xF00058)   /* background colour */
#define INT1      JAG_REG16(0xF000E0)
#define INT2      JAG_REG16(0xF000E2)
#define G_FLAGS   JAG_REG32(0xF02100)
#define G_PC      JAG_REG32(0xF02110)
#define G_CTRL    JAG_REG32(0xF02114)
#define D_FLAGS   JAG_REG32(0xF1A100)
#define D_PC      JAG_REG32(0xF1A110)
#define D_CTRL    JAG_REG32(0xF1A114)
#define JOYSTICK  JAG_REG16(0xF14000)
#define JOYBUTS   JAG_REG16(0xF14002)
#define GPU_RAM   ((volatile uint32_t *)0xF03000)   /* Tom's local RAM, 4 KB */
#define DSP_RAM   ((volatile uint32_t *)0xF1B000)   /* Jerry's local RAM, 8 KB */
#endif
