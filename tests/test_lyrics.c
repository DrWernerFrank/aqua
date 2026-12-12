#include <assert.h>
#include <stdio.h>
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
#include "../lyrics_reader.h"

int main(void) {
    lyric_data = malloc(LYRIC_BYTES+1);
    cues = malloc(LYRIC_LINES*sizeof *cues);
    assert(lyric_data && cues);
    char sidecar[] = "\xef\xbb\xbf[01:01.50][00:02.2]chorus\r\n[00:05]\n[offset:+200]";
    parse_lyrics(sidecar);
    assert(lyric_timed && cue_count == 3);
    assert(cue_at(1.99) == -1 && cue_at(2.01) == 0);
    assert(!*cues[cue_at(10)].text && !strcmp(cues[cue_at(62)].text,"chorus"));
    char invalid[] = "[ar:artist]\n[00:99]bad";
    parse_lyrics(invalid);
    assert(!cue_count);
    char tags[] = "format.tags.lyrics_eng=\"First\\nSecond \\\"quoted\\\"\"\n";
    read_lyric_tags(tags);
    assert(metadata_lyrics && !reader_open && !strcmp(lyric_data,"First\nSecond \"quoted\""));
    char tag[] = "format.tags.LYRICS=\"  Verse\\r\\n\\r\\ntwo\"";
    read_lyric_tags(tag);
    reader_layout(20);
    assert(reader_count == 3 && reader_rows[1].bytes == 0);
    assert(!strncmp(reader_rows[0].start,"  Verse",7));
    assert(!strcmp(reader_rows[2].start,"two"));
    reader_layout(5);
    reader_page = 2;
    reader_scroll(100);
    assert(reader_count > 3 && reader_top == reader_count-2);
    char enhanced[]="[00:01][00:11]<00:01>Sing <00:03>it\n[00:15]End";
    parse_lyrics(enhanced);
    assert(!strcmp(cues[0].text,"Sing it") && cues[0].letters==7);
    assert(sung_letters(0,2,20)==2.5 && sung_letters(1,12,20)==2.5);
    char timed_tag[] = "format.tags.lyrics=\"[00:01]First\\n[00:03]Second\"";
    read_lyric_tags(timed_tag);
    assert(lyric_timed && !metadata_lyrics && !reader_open && cue_count == 2);
    assert(cue_at(0.9) == -1 && cue_at(1.0) == 0 && cue_at(3.0) == 1);
    assert(!strcmp(cues[cue_at(3.0)].text, "Second"));
    char multiple_tags[] = "format.tags.lyrics=\"Plain text\"\nformat.tags.syncedlyrics=\"[00:02]Timed\\n[00:04]Next\"\n";
    read_lyric_tags(multiple_tags);
    assert(lyric_timed && !metadata_lyrics && cue_count == 2);
    assert(!strcmp(cues[cue_at(2.0)].text, "Timed"));
    char reverse_tags[] = "streams.stream.0.tags.SYNCEDLYRICS=\"[00:01]First\"\nformat.tags.lyrics=\"Plain text\"\n";
    read_lyric_tags(reverse_tags);
    assert(lyric_timed && !metadata_lyrics && !strcmp(cues[0].text, "First"));
    char plain_tags[] = "format.tags.lyrics=\"First plain\"\nformat.tags.unsyncedlyrics=\"Second plain\"\n";
    read_lyric_tags(plain_tags);
    assert(!lyric_timed && metadata_lyrics && !strcmp(lyric_data, "First plain"));
    free(word_marks);
    free(reader_rows);
    free(cues);
    free(lyric_data);
    return 0;
}
