#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * WAD selection on the Tab5: the IWADs and PWADs found in /sdcard/doom/, chosen in a menu at
 * boot and read whole into PSRAM, or the shareware WAD of the flash partition.
 */

/* Mount the card, list its WADs, show the menu when there is a choice, load the chosen files
 * and unmount the card. Call once, from the engine task, before doom_main(). */
void tab5_wad_choose(void);

/* Name of the IWAD to start ("DOOM1.WAD" for the flash partition). */
const char *tab5_wad_iwad(void);

/* Whether PrBoom's support lumps (prboom.wad, built into the firmware) must be added: the flash
 * WAD already holds them, an IWAD from the card does not. */
bool tab5_wad_needs_support(void);

/* Command line for doom_main(): "doom", then -file and the chosen PWADs. */
int tab5_wad_argv(const char ***argv);

/* A file held in memory: a WAD loaded from the card, or the built-in prboom.wad. */
bool tab5_wad_lookup(const char *name, const uint8_t **data, size_t *size);
