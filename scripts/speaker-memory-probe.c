// Checks Nemotron diarization and its speaker memory in a built C API library.
// Usage: speaker-memory-probe LIB_DIR whole|memory MODEL WAV(16 kHz mono s16)
//
// whole:  print the turns of one call over the file, to compare two libraries.
// memory: read the file as a live recording, 14 s at a time with 2 s of overlap.
//         The four speakers keep their numbers; a saved memory continues exactly
//         in another diarizer; an emptied memory starts over exactly; and whole
//         calls on the same diarizer are not affected.
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sherpa-onnx/c-api/c-api.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define API(name) __typeof__(&SherpaOnnx##name) name = (__typeof__(&SherpaOnnx##name))dlsym(lib, "SherpaOnnx" #name)

typedef const SherpaOnnxOfflineSpeakerDiarization Diarizer;
typedef const SherpaOnnxOfflineSpeakerDiarizationResult Result;
enum { HOP = 14 * 16000, OVERLAP = 2 * 16000, MAX_TEXT = 1 << 16 };
static void *lib;

// The turns as text, and the speakers seen as a bit mask.
static char *turns(Result *r, unsigned *seen) {
  API(OfflineSpeakerDiarizationResultGetNumSegments);
  API(OfflineSpeakerDiarizationResultSortByStartTime);
  API(OfflineSpeakerDiarizationDestroySegment);
  API(OfflineSpeakerDiarizationDestroyResult);
  CHECK(r);
  int32_t n = OfflineSpeakerDiarizationResultGetNumSegments(r);
  const SherpaOnnxOfflineSpeakerDiarizationSegment *s = OfflineSpeakerDiarizationResultSortByStartTime(r);
  char *text = calloc(1, MAX_TEXT);
  size_t used = 0;
  for (int32_t i = 0; i < n; ++i) {
    CHECK(s[i].speaker >= 0 && s[i].speaker < 8);
    used += snprintf(text + used, MAX_TEXT - used, "%.3f %.3f %d\n", s[i].start, s[i].end, s[i].speaker);
    CHECK(used < MAX_TEXT);
    if (seen) *seen |= 1u << s[i].speaker;
  }
  if (s) OfflineSpeakerDiarizationDestroySegment(s);
  OfflineSpeakerDiarizationDestroyResult(r);
  return text;
}

int main(int argc, char **argv) {
  CHECK(argc == 5);
  char path[4096];
  snprintf(path, sizeof path, "%s/libonnxruntime.so", argv[1]);
  CHECK(dlopen(path, RTLD_NOW | RTLD_GLOBAL));
  snprintf(path, sizeof path, "%s/libsherpa-onnx-c-api.so", argv[1]);
  lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  CHECK(lib);
  API(ReadWave);
  API(CreateOfflineSpeakerDiarization);
  API(DestroyOfflineSpeakerDiarization);
  API(OfflineSpeakerDiarizationProcess);
  const SherpaOnnxWave *wave = ReadWave(argv[4]);
  CHECK(wave && wave->sample_rate == 16000 && wave->num_samples > 3 * HOP);
  const float *audio = wave->samples;
  int32_t total = wave->num_samples;

  SherpaOnnxOfflineSpeakerDiarizationConfig config;
  memset(&config, 0, sizeof config);
  config.segmentation.pyannote.model = argv[3];
  config.segmentation.num_threads = 2;
  config.segmentation.provider = "cpu";
  config.min_duration_on = 0.3f;
  config.min_duration_off = 0.5f;
  Diarizer *d = CreateOfflineSpeakerDiarization(&config);
  CHECK(d);
  char *whole = turns(OfflineSpeakerDiarizationProcess(d, audio, total), NULL);
  if (!strcmp(argv[2], "whole")) {
    fputs(whole, stdout);
    return 0;
  }

  API(OfflineSpeakerDiarizationProcessStreamingChunk);
  API(OfflineSpeakerDiarizationSaveStreamingState);
  API(OfflineSpeakerDiarizationRestoreStreamingState);
  API(OfflineSpeakerDiarizationDestroyStreamingState);
  CHECK(OfflineSpeakerDiarizationProcessStreamingChunk && OfflineSpeakerDiarizationSaveStreamingState &&
        OfflineSpeakerDiarizationRestoreStreamingState && OfflineSpeakerDiarizationDestroyStreamingState);
  Diarizer *other = CreateOfflineSpeakerDiarization(&config);
  CHECK(other);
  int32_t size = 0;
  const float *state = OfflineSpeakerDiarizationSaveStreamingState(d, &size);
  CHECK(size == 0);
  OfflineSpeakerDiarizationDestroyStreamingState(state);

  char *first[64];
  unsigned seen = 0;
  float empty[7] = {0};
  int count = 0;
  for (int32_t begin = 0; begin < total; begin += HOP, ++count) {
    CHECK(count < 64);
    int32_t from = begin ? begin - OVERLAP : 0, end = begin + HOP < total ? begin + HOP : total;
    if (count) {  // The other diarizer continues from the saved memory.
      state = OfflineSpeakerDiarizationSaveStreamingState(d, &size);
      CHECK(size > 7 && size <= 200000);
      CHECK(OfflineSpeakerDiarizationRestoreStreamingState(other, state, size) == 1);
      memcpy(empty, state, 3 * sizeof(float));  // Version, embedding size, speakers; no frames.
      OfflineSpeakerDiarizationDestroyStreamingState(state);
    }
    first[count] = turns(OfflineSpeakerDiarizationProcessStreamingChunk(d, audio + from, end - from), &seen);
    printf("%.1f-%.1f s\n%s", from / 16000.0, end / 16000.0, first[count]);
    char *again = turns(OfflineSpeakerDiarizationProcessStreamingChunk(other, audio + from, end - from), NULL);
    CHECK(!strcmp(first[count], again));
    free(again);
    // A whole call neither reads nor changes the memory.
    if (count == 1) {
      again = turns(OfflineSpeakerDiarizationProcess(d, audio, total), NULL);
      CHECK(!strcmp(whole, again));
      free(again);
    }
  }
  printf("speakers %d in %d calls\n", __builtin_popcount(seen), count);
  CHECK(__builtin_popcount(seen) == 4);

  // An emptied memory starts a new recording without loading the model again.
  CHECK(OfflineSpeakerDiarizationRestoreStreamingState(d, empty, 7) == 1);
  char *again = turns(OfflineSpeakerDiarizationProcessStreamingChunk(d, audio, HOP), NULL);
  CHECK(!strcmp(first[0], again));
  CHECK(OfflineSpeakerDiarizationRestoreStreamingState(d, empty, 6) == 0);
  DestroyOfflineSpeakerDiarization(other);
  DestroyOfflineSpeakerDiarization(d);
  puts("PASS");
  return 0;
}
