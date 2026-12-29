/*
Java native interface to the PHOTO codec

Copyright 2026 Ahmet Inan <inan@aicodix.de>
*/

#include <jni.h>
#include "photo/decoder.h"

JNIEXPORT jintArray JNICALL
Java_com_aicodix_assempix_MainActivity_decodePhoto(
	JNIEnv *env,
	jobject thiz,
	jbyteArray JNI_data,
	jintArray JNI_size) {

	(void)thiz;
	jbyte *data = (*env)->GetByteArrayElements(env, JNI_data, NULL);
	if (!data)
		return NULL;
	struct image *image = photo_decode((const unsigned char *)data, (*env)->GetArrayLength(env, JNI_data), -1);
	(*env)->ReleaseByteArrayElements(env, JNI_data, data, JNI_ABORT);
	if (!image)
		return NULL;
	int channels = image->channels;
	jintArray JNI_pixels = (*env)->NewIntArray(env, image->total);
	jint *pixels = JNI_pixels ? (*env)->GetIntArrayElements(env, JNI_pixels, NULL) : NULL;
	if (pixels) {
		for (int i = 0; i < image->total; ++i) {
			unsigned argb = 255;
			for (int c = 0; c < 3; ++c)
				argb = (argb << 8) | clamp_image(image->buffer[channels * i + (channels == 1 ? 0 : c)], 0, 255);
			pixels[i] = (jint)argb;
		}
		(*env)->ReleaseIntArrayElements(env, JNI_pixels, pixels, 0);
		jint size[2] = { image->width, image->height };
		(*env)->SetIntArrayRegion(env, JNI_size, 0, 2, size);
	}
	delete_image(image);
	return pixels ? JNI_pixels : NULL;
}
