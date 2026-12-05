MEMORY
{
    ram : ORIGIN = 0x20000000, LENGTH = 0x20000  /*128KB。 256KBまで拡張可*/
}
SECTIONS
{
    .text   : { *(.text*)    } > ram
}
