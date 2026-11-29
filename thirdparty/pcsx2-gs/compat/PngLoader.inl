// The PNG handlers of compat/GSTextureReplacementLoaders.cpp (tools/make_loaders.py): the Windows Imaging Component on
// Windows (no libpng to build there), PCSX2's own libpng handlers elsewhere.
#if defined(_WIN32)
#include "PngWic.inl"
#elif defined(PCSX2GS_NO_PNG)
// Built without libpng's headers (CMakeLists.txt, e.g. a host where libpng-dev cannot be installed): no PNG texture
// replacements (DDS ones still load) and no PNG texture dumps.
bool PNGLoader(GSTextureReplacements::File& file, const char* filename, GSTextureReplacements::ReplacementTexture* tex, bool only_base_image)
{
	(void)file;
	(void)tex;
	(void)only_base_image;
	Console.Error("Texture replacement %s skipped: this GS was built without libpng", filename);
	return false;
}

// Texture dumping (DumpReplaceableTextures): an uncompressed PNG (zlib "stored" blocks, no libpng or zlib needed),
// RGBA8 rows as the GS hands them. Larger than a compressed file, read by any PNG decoder.
namespace
{
	u32 PngCrc(u32 crc, const u8* data, size_t size)
	{
		static u32 table[256];
		static bool ready = false;
		if (!ready)
		{
			for (u32 n = 0; n < 256; n++)
			{
				u32 c = n;
				for (int k = 0; k < 8; k++)
					c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
				table[n] = c;
			}
			ready = true;
		}
		for (size_t i = 0; i < size; i++)
			crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
		return crc;
	}

	void PngPut32(std::vector<u8>& out, u32 v)
	{
		out.push_back(static_cast<u8>(v >> 24));
		out.push_back(static_cast<u8>(v >> 16));
		out.push_back(static_cast<u8>(v >> 8));
		out.push_back(static_cast<u8>(v));
	}

	void PngChunk(std::vector<u8>& out, const char* type, const std::vector<u8>& data)
	{
		PngPut32(out, static_cast<u32>(data.size()));
		const size_t at = out.size();
		out.insert(out.end(), type, type + 4);
		out.insert(out.end(), data.begin(), data.end());
		PngPut32(out, PngCrc(0xFFFFFFFFu, out.data() + at, out.size() - at) ^ 0xFFFFFFFFu);
	}
} // namespace

bool GSTextureReplacements::SavePNGImage(const std::string& filename, u32 width, u32 height, const u8* buffer, u32 pitch)
{
	if (width == 0 || height == 0 || width > 16384 || height > 16384 || !buffer)
		return false;
	// Filter byte 0 + RGBA per row.
	const size_t row = static_cast<size_t>(width) * 4 + 1;
	std::vector<u8> raw(row * height);
	for (u32 y = 0; y < height; y++)
	{
		raw[y * row] = 0;
		std::memcpy(&raw[y * row + 1], buffer + static_cast<size_t>(y) * pitch, row - 1);
	}
	std::vector<u8> z{0x78, 0x01};
	u32 a = 1, b = 0;
	for (size_t i = 0; i < raw.size(); i++)
	{
		a = (a + raw[i]) % 65521u;
		b = (b + a) % 65521u;
	}
	for (size_t at = 0; at < raw.size(); at += 65535)
	{
		const u32 len = static_cast<u32>(std::min<size_t>(65535, raw.size() - at));
		z.push_back(at + len == raw.size() ? 1 : 0);
		z.push_back(static_cast<u8>(len));
		z.push_back(static_cast<u8>(len >> 8));
		z.push_back(static_cast<u8>(~len));
		z.push_back(static_cast<u8>(~len >> 8));
		z.insert(z.end(), raw.begin() + at, raw.begin() + at + len);
	}
	PngPut32(z, (b << 16) | a);
	std::vector<u8> ihdr;
	PngPut32(ihdr, width);
	PngPut32(ihdr, height);
	ihdr.insert(ihdr.end(), {8, 6, 0, 0, 0}); // 8 bits, RGBA, deflate, adaptive filtering, no interlace
	std::vector<u8> png{0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
	PngChunk(png, "IHDR", ihdr);
	PngChunk(png, "IDAT", z);
	PngChunk(png, "IEND", {});
	// Written next to the final name and renamed, so a crash never leaves a truncated dump the loader would read.
	const std::string temp = filename + ".tmp";
	std::FILE* fp = FileSystem::OpenCFile(temp.c_str(), "wb");
	if (!fp)
		return false;
	const bool written = std::fwrite(png.data(), 1, png.size(), fp) == png.size();
	if (std::fclose(fp) != 0 || !written || !FileSystem::RenamePath(temp.c_str(), filename.c_str()))
	{
		FileSystem::DeleteFilePath(temp.c_str());
		return false;
	}
	return true;
}
#else
#include "PngLibpng.inl"
#endif
