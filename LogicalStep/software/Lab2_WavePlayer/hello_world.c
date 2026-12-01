/*
 * "Hello World" example.
 *
 * This example prints 'Hello from Nios II' to the STDOUT stream. It runs on
 * the Nios II 'standard', 'full_featured', 'fast', and 'low_cost' example
 * designs. It runs with or without the MicroC/OS-II RTOS and requires a STDOUT
 * device in your system's hardware.
 * The memory footprint of this hosted application is ~69 kbytes by default
 * using the standard reference design.
 *
 * For a reduced footprint version of this template, and an explanation of how
 * to reduce the memory footprint for a given application, see the
 * "small_hello_world" template.
 *
 */

/*=========================================================================*/
/*  Includes                                                               */
/*=========================================================================*/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include <system.h>
#include <sys/alt_alarm.h>
#include <sys/alt_irq.h>

#include <io.h>

#include "fatfs.h"
#include "diskio.h"

#include "ff.h"
#include "monitor.h"
#include "uart.h"

#include "alt_types.h"

#include <altera_up_avalon_audio.h>
#include <altera_up_avalon_audio_and_video_config.h>

static void put_rc(FRESULT rc);
int isWav(char *filename);
FATFS Fatfs[_VOLUMES];          /* File system object for each logical drive */

#define MAX_SONGS 20
#define SONG_NAME_LENGTH 20

static char song_names[MAX_SONGS][SONG_NAME_LENGTH];
static unsigned long song_sizes[MAX_SONGS];
static unsigned int song_count;
static alt_alarm disk_alarm;

static alt_u32 service_disk_timer(void *context)
{
    (void)context;
    ffs_DiskIOTimerproc();
    return 10;  /* 10 ms on the WavePlayer BSP. */
}

#define BUTTON_PREVIOUS (1u << 3)
#define BUTTON_STOP       (1u << 2)
#define BUTTON_PLAY_PAUSE (1u << 1)
#define BUTTON_NEXT     (1u << 0)
#define BUTTON_MASK     (BUTTON_PREVIOUS | BUTTON_PLAY_PAUSE | BUTTON_STOP | BUTTON_NEXT)

static volatile unsigned int button_event;
static unsigned int stable_buttons;

static void button_isr(void *context, alt_u32 id)
{
    (void)context;
    (void)id;

    IOWR(BUTTON_PIO_BASE, 2, 0);  /* Mask interrupts during debounce. */
    IOWR(TIMER_0_BASE, 1, 0x5);  /* Start the one-shot with IRQ enabled. */
    IOWR(BUTTON_PIO_BASE, 3, 0);  /* Clear captured edges. */
}

static void timer_isr(void *context, alt_u32 id)
{
    unsigned int pressed;

    (void)context;
    (void)id;

    /* The inputs are active low. Report only newly pressed buttons. */
    pressed = ~IORD(BUTTON_PIO_BASE, 0) & BUTTON_MASK;
    button_event |= pressed & ~stable_buttons;
    stable_buttons = pressed;

    IOWR(TIMER_0_BASE, 0, 0);              /* Clear the timeout. */
    IOWR(BUTTON_PIO_BASE, 3, 0);           /* Clear bounce edges. */
    IOWR(BUTTON_PIO_BASE, 2, BUTTON_MASK); /* Re-enable button IRQs. */
}

static void init_buttons(void)
{
    /* timer_0 runs at 50 MHz. For 15 ms, load 750,000 - 1 cycles. */
    IOWR(BUTTON_PIO_BASE, 2, 0);
    IOWR(TIMER_0_BASE, 1, 0x9);  /* Stop the timer and select one-shot mode. */
    IOWR(TIMER_0_BASE, 2, 0x71AF);
    IOWR(TIMER_0_BASE, 3, 0x000B);
    IOWR(TIMER_0_BASE, 0, 0);

    stable_buttons = ~IORD(BUTTON_PIO_BASE, 0) & BUTTON_MASK;
    IOWR(BUTTON_PIO_BASE, 3, 0);
    alt_irq_register(BUTTON_PIO_IRQ, NULL, button_isr);
    alt_irq_register(TIMER_0_IRQ, NULL, timer_isr);
    IOWR(BUTTON_PIO_BASE, 2, BUTTON_MASK);
}

static void show_track(FILE *lcd, unsigned int track, const char *status)
{
    fprintf(lcd, "\x1b[2J\x1b[1;1H%u %s", track + 1, song_names[track]);
    fprintf(lcd, "\x1b[2;1H%s", status);
    fflush(lcd);
}

/* Leave the file positioned at the first stereo frame. */
static int find_wav_data(FIL *file, uint32_t *data_bytes)
{
    uint8_t header[12];
    uint8_t chunk[8];
    uint32_t bytes_read;

    if (f_read(file, header, sizeof(header), &bytes_read) != FR_OK
        || bytes_read != sizeof(header)
        || memcmp(header, "RIFF", 4) != 0
        || memcmp(header + 8, "WAVE", 4) != 0) {
        return 0;
    }

    while (f_read(file, chunk, sizeof(chunk), &bytes_read) == FR_OK
           && bytes_read == sizeof(chunk)) {
        uint32_t size = (uint32_t)chunk[4]
                      | ((uint32_t)chunk[5] << 8)
                      | ((uint32_t)chunk[6] << 16)
                      | ((uint32_t)chunk[7] << 24);
        uint32_t position = f_tell(file);
        uint32_t remaining = f_size(file) - position;

        if (size > remaining) {
            return 0;
        }

        if (memcmp(chunk, "data", 4) == 0) {
            *data_bytes = size;
            return size != 0 && size % 4 == 0;
        }

        /* Skip the chunk and its pad byte if its size is odd. */
        if ((size & 1u) > remaining - size
            || f_lseek(file, position + size + (size & 1u)) != FR_OK) {
            return 0;
        }
    }

    return 0;
}

int main(void)
{
    DIR directory;
    FILINFO file_info;
    FILE *lcd;
    unsigned int track = 0;  /* Index 0 is the first song. */
    enum { STOPPED, PLAYING, PAUSED } state = STOPPED;
    alt_up_audio_dev *audio;
    FIL song;
    static uint8_t buffer[8192] __attribute__((aligned(4)));
    uint32_t remaining = 0;
    uint32_t buffer_size = 0;
    uint32_t position = 0;


    static const char *const playback_status[] = {
        "PBACK-NORM SPD",
        "PBACK-HALF SPD",
        "PBACK-DBL SPD",
        "PBACK-MONO"
    };
    unsigned int playback_mode = 0;
    unsigned int repeated_frame = 0;

    /* Set up the SD interface and its timeout timer as in Phase 2. */
    ffs_DiskIOInit();
    alt_alarm_start(&disk_alarm, 10, service_disk_timer, NULL);
    disk_initialize(0);
    put_rc(f_mount(0, &Fatfs[0]));

    /* Build the song index from the SD card's root directory. */
    if (f_opendir(&directory, "0:/") == FR_OK) {
        while (song_count < MAX_SONGS
               && f_readdir(&directory, &file_info) == FR_OK
               && file_info.fname[0] != '\0') {
            if (!(file_info.fattrib & AM_DIR) && isWav(file_info.fname)) {
                strcpy(song_names[song_count], file_info.fname);
                song_sizes[song_count] = file_info.fsize;
                song_count++;
            }
        }
    }

    lcd = fopen(LCD_DISPLAY_NAME, "w");
     if (lcd == NULL || song_count == 0) {
         return 0;
     }

     show_track(lcd, track, "STOPPED");

     audio = alt_up_audio_open_dev(AUDIO_NAME);
     if (audio == NULL) {
         return 0;
     }

     init_buttons();

     for (;;) {
         unsigned int event;
         alt_irq_context irq_context;

         irq_context = alt_irq_disable_all();
         event = button_event;
         button_event = 0;
         alt_irq_enable_all(irq_context);

         if (event == BUTTON_PREVIOUS || event == BUTTON_NEXT) {
             int keep_playing = (state == PLAYING);

             if (state != STOPPED) {
                 alt_up_audio_reset_audio_core(audio);
                 f_close(&song);
             }

             if (event == BUTTON_PREVIOUS) {
                 track = (track == 0) ? song_count - 1 : track - 1;
             } else {
                 track = (track + 1) % song_count;
             }

             state = STOPPED;
             show_track(lcd, track, "STOPPED");

             /* Reuse the existing start logic when changing tracks mid-play. */
             event = keep_playing ? BUTTON_PLAY_PAUSE : 0;
         }

         if (event == BUTTON_STOP) {
             if (state != STOPPED) {
                 alt_up_audio_reset_audio_core(audio);
                 f_close(&song);
                 state = STOPPED;
                 show_track(lcd, track, "STOPPED");
             }
         } else if (event == BUTTON_PLAY_PAUSE) {
             if (state == PLAYING) {
                 state = PAUSED;
                 show_track(lcd, track, "PAUSED");
             } else if (state == PAUSED) {
                 state = PLAYING;
                 show_track(lcd, track, playback_status[playback_mode]);
             } else if (f_open(&song, song_names[track], FA_READ) == FR_OK) {
                 if (find_wav_data(&song, &remaining)) {
                     position = 0;
                     buffer_size = 0;
                     playback_mode = IORD(SWITCH_PIO_BASE, 0) & 0x3u;
                     repeated_frame = 0;
                     state = PLAYING;
                     show_track(lcd, track, playback_status[playback_mode]);
                 } else {
                     f_close(&song);
                 }
             }
         }

         if (state != PLAYING) {
             continue;
         }

         if (position == buffer_size) {
             if (remaining == 0) {
                 /* Wait for both output FIFOs to drain at the end of a track. */
                 if (alt_up_audio_write_fifo_space(audio, ALT_UP_AUDIO_LEFT) == 128
                     && alt_up_audio_write_fifo_space(audio, ALT_UP_AUDIO_RIGHT) == 128) {
                     f_close(&song);
                     state = STOPPED;
                     show_track(lcd, track, "STOPPED");
                 }
                 continue;
             }

             uint32_t count = remaining < sizeof(buffer)
                            ? remaining : sizeof(buffer);

             if (f_read(&song, buffer, count, &buffer_size) != FR_OK
                 || buffer_size != count) {
                 f_close(&song);
                 state = STOPPED;
                 show_track(lcd, track, "STOPPED");
                 continue;
             }

             remaining -= buffer_size;
             position = 0;
         }

         /* Write one stereo frame when both channels have room. */
         if (alt_up_audio_write_fifo_space(audio, ALT_UP_AUDIO_LEFT) > 0
             && alt_up_audio_write_fifo_space(audio, ALT_UP_AUDIO_RIGHT) > 0) {
             unsigned int left = buffer[position]
                               | ((unsigned int)buffer[position + 1] << 8);
             unsigned int right = buffer[position + 2]
                                | ((unsigned int)buffer[position + 3] << 8);

             if (playback_mode == 3u) {
                 right = left;
             }

             alt_up_audio_write_fifo(audio, &left, 1, ALT_UP_AUDIO_LEFT);
             alt_up_audio_write_fifo(audio, &right, 1, ALT_UP_AUDIO_RIGHT);

             if (playback_mode == 1u && repeated_frame == 0u) {
                 repeated_frame = 1;
             } else {
                 repeated_frame = 0;
                 if (playback_mode == 2u && buffer_size - position >= 8u) {
                     position += 8;
                 } else {
                     position += 4;
                 }
             }
         }

     }
    return 0;
}

static void put_rc(FRESULT rc)
{
    const char *str =
        "OK\0" "DISK_ERR\0" "INT_ERR\0" "NOT_READY\0" "NO_FILE\0" "NO_PATH\0"
        "INVALID_NAME\0" "DENIED\0" "EXIST\0" "INVALID_OBJECT\0" "WRITE_PROTECTED\0"
        "INVALID_DRIVE\0" "NOT_ENABLED\0" "NO_FILE_SYSTEM\0" "MKFS_ABORTED\0" "TIMEOUT\0"
        "LOCKED\0" "NOT_ENOUGH_CORE\0" "TOO_MANY_OPEN_FILES\0";
    FRESULT i;

    for (i = 0; i != rc && *str; i++) {
        while (*str++);
    }
    printf("rc=%u FR_%s\n", (uint32_t) rc, str);
}


int isWav(char *filename)
{
    const char *extension = strrchr(filename, '.');

    return extension != NULL
        && (strcmp(extension, ".wav") == 0
            || strcmp(extension, ".WAV") == 0);
}
