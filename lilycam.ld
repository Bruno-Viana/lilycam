/* vita-elf-create appends ~3 KB of SCE module data right after the code segment and
 * fails ("segment 1 overlaps") when the code happens to end close to the next page,
 * where the data segment starts. Ending the code segment just past a page boundary
 * always leaves ~4 KB of room. Added to the default linker script via INSERT. */
SECTIONS
{
  /* filled from a read-only constant in main.c so the code segment stays R+X */
  .lilycam_pad : { . = ALIGN(0x1000); KEEP(*(.lilycam_pad_in)) }
}
INSERT AFTER .eh_frame;
