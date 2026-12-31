/* Group hot code (.text.hot) contiguously ahead of cold code for Cortex-A9 L1I locality. */
SECTIONS
{
    .text.hot : ALIGN(32)
    {
        *(.text.hot .text.hot.*)
    }
}
INSERT BEFORE .text;

/* vita-elf-create appends SCE module metadata to PT_LOAD[0] (.text / .eh_frame).
 * Reserve a 16 KiB gap before writable data so large recompiled ELF binaries
 * never collide with the segment alignment boundary. */
SECTIONS
{
    . = ALIGN(0x1000);
    . += 0x4000;
}
INSERT AFTER .eh_frame;
