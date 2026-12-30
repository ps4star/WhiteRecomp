// xrc_wasm_fs.cpp - the browser build's game folder (tools/xrc_build.sh wasm): a WASMFS backend whose files are read
// from the web server with synchronous HTTP range requests (xrc_wasm.js xrc_wasm_read -- on the thread that reads: the
// game's threads are web workers, where a synchronous request is allowed). Read-only; each file's size from the
// server's list of the folder (xrc_wasm.c), so a file is only fetched where it is read. 64-bit sizes (WASMFS's own
// JS-implemented backend has a 32-bit getSize: the game's archives are near 2 GB).
#include <errno.h>
#include <memory>
#include <string>
#include <unistd.h>
#include "backend.h"
#include "memory_backend.h"
#include "wasmfs.h"

extern "C" int xrc_wasm_read(const char *url, void *buf, double len, double off);

namespace wasmfs {
class XrcHttpFile : public DataFile {
	std::string url;
	off_t size;
	int open(oflags_t) override { return 0; }
	int close() override { return 0; }
	ssize_t write(const uint8_t *, size_t, off_t) override { return -EROFS; }
	ssize_t read(uint8_t *buf, size_t len, off_t off) override {
		if (off >= size || !len) return 0;
		if ((off_t)len > size - off) len = (size_t)(size - off);
		int r = xrc_wasm_read(url.c_str(), buf, (double)len, (double)off);
		return r < 0 ? -EIO : r;
	}
	int flush() override { return 0; }
	off_t getSize() override { return size; }
	int setSize(off_t) override { return -EROFS; }
public:
	XrcHttpFile(mode_t mode, backend_t b, std::string u, off_t s) : DataFile(mode, b), url(std::move(u)), size(s) {}
};
static std::string next_url;
static off_t next_size;
class XrcHttpBackend : public Backend {
public:
	std::shared_ptr<DataFile> createFile(mode_t mode) override { return std::make_shared<XrcHttpFile>(mode, this, next_url, next_size); }
	std::shared_ptr<Directory> createDirectory(mode_t mode) override { return std::make_shared<MemoryDirectory>(mode, this); }
	std::shared_ptr<Symlink> createSymlink(std::string target) override { return std::make_shared<MemorySymlink>(target, this); }
};
extern "C" {
int wasmfs_create_file(const char *pathname, mode_t mode, backend_t backend); /* (WASMFS's, C linkage) */
// path (its folders made already) -> the file at url, size bytes; 0, else -1
int xrc_wasm_add_file(const char *path, const char *url, double size) {
	static backend_t be;
	if (!be) be = wasmFS.addBackend(std::make_unique<XrcHttpBackend>());
	next_url = url;
	next_size = (off_t)size;
	int fd = wasmfs_create_file(path, 0644, be);
	if (fd < 0) return -1;
	::close(fd);
	return 0;
}
}
} // namespace wasmfs
