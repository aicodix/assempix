/*
Keep the original PHOTO bits in a PNG picture

Copyright 2026 Ahmet Inan <inan@aicodix.de>
*/

package com.aicodix.assempix;

import java.nio.ByteBuffer;
import java.util.zip.CRC32;

// The bits are in a chunk named phTO: ancillary, so other software ignores it, private,
// and unsafe to copy, so editors must drop it when they change the pixels.
final class PhotoChunk {
	private static final int TYPE = 0x7068544F;

	private PhotoChunk() {
	}

	// Insert right after the IHDR chunk, so it can be found without reading the pixels.
	static byte[] embed(byte[] png, byte[] photo) {
		int signatureAndHeader = 8 + 25;
		ByteBuffer buffer = ByteBuffer.allocate(png.length + 12 + photo.length);
		buffer.put(png, 0, signatureAndHeader);
		buffer.putInt(photo.length);
		buffer.putInt(TYPE);
		buffer.put(photo);
		CRC32 crc = new CRC32();
		crc.update(buffer.array(), signatureAndHeader + 4, 4 + photo.length);
		buffer.putInt((int) crc.getValue());
		buffer.put(png, signatureAndHeader, png.length - signatureAndHeader);
		return buffer.array();
	}
}
