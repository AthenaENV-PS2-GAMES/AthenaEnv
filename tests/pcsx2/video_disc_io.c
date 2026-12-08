#include <errno.h>
#include <stdio.h>
#include <unistd.h>

#include <athena/disc_io.h>
#include <athena/font.h>
#include <athena/graphics.h>
#include <athena/sound.h>
#include <athena/video.h>

static AthenaFont *font;
static const char clip_path[] = "CLIP.M2V";
static const char audio_path[] = "TONE.WAV";

static void present(AthenaVideo *video, const char *stage, const char *detail,
	Color background)
{
	clearScreen(background);
	if (font) {
		athena_font_print(font, 32, 32, stage);
		if (detail)
			athena_font_print(font, 32, 66, detail);
	}
	if (video) {
		athena_video_update(video);
		athena_video_draw(video, 32, 76, 320, 240);
	}
	flipScreen();
}

int athena_main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	const char *failure = "semaforo optico";
	AthenaSoundStream *audio = NULL;
	AthenaVideo *video = NULL;
	AthenaVideoInfo info;
	AthenaVideoError error;
	AthenaDiscIoStats start, opened, before_destroy, after_destroy, end;
	char cwd[256];
	char detail[128] = "";
	char summary[256];

	graphics_service_init();
	font = athena_font_load_ex(NULL, 20, NULL);
	bool optical = athena_disc_io_path(clip_path);
	const char *origin = getcwd(cwd, sizeof(cwd)) ? cwd : "CWD indisponivel";
	printf("VIDEO_DISC_IO optical=%d cwd=%s\n", optical, origin);
	if (!athena_disc_io_set_enabled(true))
		goto done;

	/* With no audio open, this acquisition delta belongs to the probe. */
	present(NULL, "Verificando o MPEG-2", optical ? "Modo ISO" : "Modo arquivos locais",
		0x80101010);
	athena_disc_io_stats(&start);
	AthenaVideoError probe = athena_video_probe(clip_path, &info);
	int open_errno = probe == ATHENA_VIDEO_ERROR_OPEN ? errno : 0;
	athena_disc_io_stats(&opened);
	unsigned probe_ops = opened.acquisitions - start.acquisitions;
	printf("VIDEO_DISC_IO probe=%s errno=%d supported=%d frames=%d acquisitions=%u\n",
		athena_video_error_name(probe), open_errno, info.supported, info.frames, probe_ops);
	failure = "probe";
	if (probe != ATHENA_VIDEO_OK || !info.supported || info.frames < 2 ||
		(optical ? probe_ops < 7 : probe_ops != 0)) {
		snprintf(detail, sizeof(detail), "CLIP.M2V: %s | errno: %d\n"
			"Quadros: %d | Suportado: %d | Acessos: %u",
			athena_video_error_name(probe), open_errno, info.frames, info.supported, probe_ops);
		goto done;
	}

	failure = "abertura do audio";
	present(NULL, "Iniciando o audio", NULL, 0x80101010);
	int audio_result;
	audio = athena_sound_stream_open(audio_path, &audio_result);
	if (!audio) {
		snprintf(detail, sizeof(detail), "TONE.WAV: erro %d", audio_result);
		goto done;
	}
	athena_sound_stream_set_loop(audio, true);
	failure = "inicio do audio";
	audio_result = athena_sound_stream_play(audio, 0);
	if (audio_result != ATHENA_SOUND_OK) {
		snprintf(detail, sizeof(detail), "TONE.WAV: erro %d", audio_result);
		goto done;
	}
	uint32_t underruns = athena_sound_stream_underruns();

	failure = "abertura do video";
	present(NULL, "Abrindo o video", NULL, 0x80101010);
	video = athena_video_create(clip_path, &error);
	if (!video) {
		printf("VIDEO_DISC_IO open=%s\n", athena_video_error_name(error));
		snprintf(detail, sizeof(detail), "CLIP.M2V: %s", athena_video_error_name(error));
		goto done;
	}
	athena_video_play(video);
	puts("VIDEO_DISC_IO PLAY");
	for (int i = 0; i < 900 && !athena_video_is_ended(video); i++)
		present(video, "Video e audio ate o fim do video", NULL, 0x80101010);
	printf("VIDEO_DISC_IO eof=%d frame=%d\n", athena_video_is_ended(video),
		athena_video_get_current_frame(video));
	failure = "EOF";
	if (!athena_video_is_ended(video) || athena_video_get_current_frame(video) < 1)
		goto done;

	athena_video_set_loop(video, true);
	athena_video_play(video);
	uint32_t position = athena_sound_stream_get_position(audio);
	bool audio_advanced = false;
	for (int i = 0; i < 1200; i++) {
		present(video, "Video em loop com audio", NULL, 0x80101010);
		audio_advanced |= athena_sound_stream_get_position(audio) != position;
		if (athena_video_get_loop_count(video) >= 2 &&
			athena_video_get_current_frame(video) >= info.frames / 2)
			break;
	}
	printf("VIDEO_DISC_IO loops=%d frame=%d playing=%d audioAdvanced=%d\n",
		athena_video_get_loop_count(video), athena_video_get_current_frame(video),
		athena_video_is_playing(video), audio_advanced);
	failure = "reinicio, loop ou audio simultaneo";
	if (athena_video_get_loop_count(video) < 2 || !athena_video_is_playing(video) ||
		athena_video_get_current_frame(video) < info.frames / 2 || !audio_advanced)
		goto done;

	int loops = athena_video_get_loop_count(video);
	present(video, "Destruindo o video durante a reproducao", NULL, 0x80101010);
	athena_disc_io_stats(&before_destroy);
	athena_video_destroy(video);
	video = NULL;
	athena_disc_io_stats(&after_destroy);
	position = athena_sound_stream_get_position(audio);
	audio_advanced = false;
	for (int i = 0; i < 90; i++) {
		present(NULL, "Audio apos destruir o video", NULL, 0x80101010);
		audio_advanced |= athena_sound_stream_get_position(audio) != position;
	}
	athena_disc_io_stats(&end);
	unsigned audio_ops = end.acquisitions - after_destroy.acquisitions;
	unsigned missed_feeds = athena_sound_stream_underruns() - underruns;
	printf("VIDEO_DISC_IO destroyOps=%u afterDestroyOps=%u audioAdvanced=%d underruns=%u\n",
		after_destroy.acquisitions - before_destroy.acquisitions,
		audio_ops, audio_advanced, missed_feeds);
	bool io_ok = optical ? after_destroy.acquisitions > before_destroy.acquisitions && audio_ops > 0 :
		end.acquisitions == opened.acquisitions;
	failure = "destroy ou audio apos destroy";
	if (io_ok && audio_advanced)
		failure = NULL;
	snprintf(detail, sizeof(detail), "Probe: %d quadros | Loops: %d\n"
		"Acessos opticos do audio apos destroy: %u\nUnderruns: %u",
		info.frames, loops, audio_ops, missed_feeds);

done:
	athena_video_destroy(video);
	if (audio)
		athena_sound_stream_destroy(audio);
	if (failure) {
		printf("VIDEO_DISC_IO FAIL %s\n", failure);
		snprintf(summary, sizeof(summary), "Etapa: %s\nOrigem: %.55s\n%s",
			failure, origin, detail);
	} else {
		puts("VIDEO_DISC_IO PASS");
		snprintf(summary, sizeof(summary), "Modo: %s\n%s", optical ? "ISO" : "arquivos locais",
			detail);
	}
	for (;;)
		present(NULL, failure ? "AthenaEnv / Video: FAIL" : "AthenaEnv / Video: PASS",
			summary, failure ? 0x80202080 : 0x80206018);
}
