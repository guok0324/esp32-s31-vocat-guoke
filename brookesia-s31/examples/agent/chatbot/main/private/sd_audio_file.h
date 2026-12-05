#pragma once

#include <stdio.h>

FILE *vocat_audio_fopen(const char *path, const char *mode);
int vocat_audio_fclose(FILE *file);

#define fopen vocat_audio_fopen
#define fclose vocat_audio_fclose
