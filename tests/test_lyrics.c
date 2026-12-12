#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#ifdef _WIN32
#define strcasecmp _stricmp
#define strncasecmp _strnicmp
#else
#include <strings.h>
#endif
#include "../lyrics.h"

int main(void) {
    lyric_data = malloc(LYRIC_BYTES+1);
    cues = malloc(LYRIC_LINES*sizeof *cues);
    assert(lyric_data && cues);
    char sidecar[] = "\xef\xbb\xbf[01:01.50][00:02.2]chorus\r\n[00:05]\n[offset:+200]";
    parse_lyrics(sidecar, 0);
    assert(lyric_timed && cue_count == 3);
    assert(cue_at(1.99) == -1 && cue_at(2.01) == 0);
    assert(!*cues[cue_at(10)].text && !strcmp(cues[cue_at(62)].text,"chorus"));
    char invalid[] = "[ar:artist]\n[00:99]bad";
    parse_lyrics(invalid,0);
    assert(!cue_count);
    char tags[] = "format.tags.lyrics_eng=\"First\\nSecond \\\"quoted\\\"\"\n";
    read_lyric_tags(tags);
    assert(!lyric_timed && cue_count == 2 && !strcmp(cues[1].text,"Second \"quoted\""));
    char tagged_lrc[] = "streams.stream.0.tags.LYRICS=\"heading\\n[00:02]two\\n[00:01]one\"";
    read_lyric_tags(tagged_lrc);
    assert(lyric_timed && cue_count == 2 && !strcmp(cues[cue_at(1)].text,"one"));
    free(cues);
    free(lyric_data);
    return 0;
}
