/*
 * SPDX-License-Identifier: MIT
 * Copyright 2026, RenkuOS Contributors. All rights reserved.
 */

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "FUSELowLevel.h"
#include "guid.h"
#include "gpt_known_guids.h"


namespace {

static const uint64_t kTestFileHandle = 0x1122334455667788ULL;
static const uint64_t kTestDirHandle = 0xCAFEBABE12345678ULL;
static const char* kTestSymlinkTarget = "dir/subdir/target_file";
static const char* kTestXattrName = "com.apple.test";
static const char* kTestXattrValue = "hello-apfs-xattr";
static const char kTestXattrList[] = "attr1\0attr2\0";

static bool sReadDirSawExpectedHandle = false;
static bool sReleaseSawExpectedHandle = false;
static bool sReleaseDirSawExpectedHandle = false;


static void
mock_opendir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info* fi)
{
	(void)ino;
	fi->fh = kTestDirHandle;
	fuse_reply_open(req, fi);
}


static void
mock_releasedir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info* fi)
{
	(void)ino;
	sReleaseDirSawExpectedHandle = (fi != NULL && fi->fh == kTestDirHandle);
	fuse_reply_err(req, 0);
}


static void
mock_readdir(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
	struct fuse_file_info* fi)
{
	(void)ino;
	(void)off;
	sReadDirSawExpectedHandle = (fi != NULL && fi->fh == kTestDirHandle);

	char localBuf[256];
	memset(localBuf, 0, sizeof(localBuf));
	struct stat st;
	memset(&st, 0, sizeof(st));
	st.st_ino = 42;
	st.st_mode = S_IFREG | 0644;

	size_t needed = fuse_add_direntry(req, NULL, 0, "file.txt", NULL, 0);
	assert(needed > 0 && needed <= sizeof(localBuf) && needed <= size);
	size_t written = fuse_add_direntry(req, localBuf, needed, "file.txt", &st,
		needed);
	assert(written == needed);
	fuse_reply_buf(req, localBuf, written);
}


static void
mock_open(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info* fi)
{
	(void)ino;
	fi->fh = kTestFileHandle;
	fuse_reply_open(req, fi);
}


static void
mock_read_eof(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
	struct fuse_file_info* fi)
{
	(void)ino;
	(void)size;
	(void)off;
	assert(fi != NULL && fi->fh == kTestFileHandle);
	fuse_reply_buf(req, NULL, 0);
}


static void
mock_release(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info* fi)
{
	(void)ino;
	sReleaseSawExpectedHandle = (fi != NULL && fi->fh == kTestFileHandle);
	fuse_reply_err(req, 0);
}


static void
mock_readlink(fuse_req_t req, fuse_ino_t ino)
{
	(void)ino;
	fuse_reply_readlink(req, kTestSymlinkTarget);
}


static void
mock_getxattr(fuse_req_t req, fuse_ino_t ino, const char* name, size_t size)
{
	(void)ino;
	if (strcmp(name, kTestXattrName) != 0) {
		fuse_reply_err(req, ENODATA);
		return;
	}
	size_t len = strlen(kTestXattrValue);
	if (size == 0)
		fuse_reply_xattr(req, len);
	else if (size < len)
		fuse_reply_err(req, ERANGE);
	else
		fuse_reply_buf(req, kTestXattrValue, len);
}


static void
mock_listxattr(fuse_req_t req, fuse_ino_t ino, size_t size)
{
	(void)ino;
	size_t len = sizeof(kTestXattrList) - 1;
	if (size == 0)
		fuse_reply_xattr(req, len);
	else if (size < len)
		fuse_reply_err(req, ERANGE);
	else
		fuse_reply_buf(req, kTestXattrList, len);
}


static int
mock_dirent_filler(void* cookie, char* buf, size_t bufsize, const char* name,
	const struct stat* st, off_t offset)
{
	(void)cookie;
	(void)offset;
	struct dirent* entry = (struct dirent*)buf;
	entry->d_ino = st->st_ino;
	entry->d_reclen = (unsigned short)bufsize;
	strlcpy(entry->d_name, name, bufsize - offsetof(struct dirent, d_name));
	return 0;
}


static void
TestOpenDirAndReadDir()
{
	struct fuse_lowlevel_ops ops;
	memset(&ops, 0, sizeof(ops));
	ops.opendir = mock_opendir;
	ops.readdir = mock_readdir;
	ops.releasedir = mock_releasedir;

	struct fuse_file_info fi;
	memset(&fi, 0, sizeof(fi));

	int result = fuse_ll_opendir(&ops, 1, &fi);
	assert(result == 0);
	assert(fi.fh == kTestDirHandle);

	char outBuf[256];
	memset(outBuf, 0, sizeof(outBuf));
	sReadDirSawExpectedHandle = false;
	result = fuse_ll_readdir(&ops, 1, NULL, outBuf, sizeof(outBuf),
		mock_dirent_filler, 0, &fi);
	assert(result > 0);
	assert(sReadDirSawExpectedHandle);

	struct dirent* entry = (struct dirent*)outBuf;
	assert(entry->d_ino == 42);
	assert(strcmp(entry->d_name, "file.txt") == 0);

	sReleaseDirSawExpectedHandle = false;
	result = fuse_ll_releasedir(&ops, 1, &fi);
	assert(result == 0);
	assert(sReleaseDirSawExpectedHandle);

	printf("PASS: TestOpenDirAndReadDir\n");
}


static void
TestOpenReadEofAndRelease()
{
	struct fuse_lowlevel_ops ops;
	memset(&ops, 0, sizeof(ops));
	ops.open = mock_open;
	ops.read = mock_read_eof;
	ops.release = mock_release;

	struct fuse_file_info fi;
	memset(&fi, 0, sizeof(fi));

	int result = fuse_ll_open(&ops, 10, &fi);
	assert(result == 0);
	assert(fi.fh == kTestFileHandle);

	char buf[16];
	memset(buf, 0xAA, sizeof(buf));
	result = fuse_ll_read(&ops, 10, buf, sizeof(buf), 0, &fi);
	assert(result == 0);
	assert((unsigned char)buf[0] == 0xAA);

	sReleaseSawExpectedHandle = false;
	result = fuse_ll_release(&ops, 10, &fi);
	assert(result == 0);
	assert(sReleaseSawExpectedHandle);

	printf("PASS: TestOpenReadEofAndRelease\n");
}


static void
TestReadLink()
{
	struct fuse_lowlevel_ops ops;
	memset(&ops, 0, sizeof(ops));
	ops.readlink = mock_readlink;

	char buf[64];
	memset(buf, 0x55, sizeof(buf));
	int result = fuse_ll_readlink(&ops, 20, buf, sizeof(buf));
	assert(result == (int)strlen(kTestSymlinkTarget));
	assert(strcmp(buf, kTestSymlinkTarget) == 0);

	// Verify truncation respects buffer size
	char smallBuf[8];
	memset(smallBuf, 0x55, sizeof(smallBuf));
	result = fuse_ll_readlink(&ops, 20, smallBuf, sizeof(smallBuf));
	assert(result == (int)strlen(kTestSymlinkTarget));
	assert(smallBuf[sizeof(smallBuf) - 1] == '\0');
	assert(strncmp(smallBuf, kTestSymlinkTarget, sizeof(smallBuf) - 1) == 0);

	printf("PASS: TestReadLink\n");
}


static void
TestReplyXattr()
{
	struct fuse_lowlevel_ops ops;
	memset(&ops, 0, sizeof(ops));
	ops.getxattr = mock_getxattr;
	ops.listxattr = mock_listxattr;

	// Query size via fuse_reply_xattr
	int size = fuse_ll_getxattr(&ops, 30, kTestXattrName, NULL, 0);
	assert(size == (int)strlen(kTestXattrValue));

	// Read value
	char valBuf[64];
	memset(valBuf, 0, sizeof(valBuf));
	int readSize = fuse_ll_getxattr(&ops, 30, kTestXattrName, valBuf,
		sizeof(valBuf));
	assert(readSize == size);
	assert(memcmp(valBuf, kTestXattrValue, size) == 0);

	// Missing xattr returns -ENODATA
	int missing = fuse_ll_getxattr(&ops, 30, "nonexistent", NULL, 0);
	assert(missing == -ENODATA);

	// listxattr size query via fuse_reply_xattr
	int listSize = fuse_ll_listxattr(&ops, 30, NULL, 0);
	assert(listSize == (int)(sizeof(kTestXattrList) - 1));

	char listBuf[64];
	memset(listBuf, 0, sizeof(listBuf));
	int listRead = fuse_ll_listxattr(&ops, 30, listBuf, sizeof(listBuf));
	assert(listRead == listSize);
	assert(memcmp(listBuf, kTestXattrList, listSize) == 0);

	printf("PASS: TestReplyXattr\n");
}


static void
TestAppleAPFSGuid()
{
	static const static_guid kExpectedAPFS = {
		0x7C3457EF, 0x0000, 0x11AA, 0xAA1100306543ECACLL
	};

	bool found = false;
	for (size_t i = 0; i < sizeof(kTypeMap) / sizeof(kTypeMap[0]); i++) {
		if (kTypeMap[i].guid.data1 == kExpectedAPFS.data1
			&& kTypeMap[i].guid.data2 == kExpectedAPFS.data2
			&& kTypeMap[i].guid.data3 == kExpectedAPFS.data3
			&& kTypeMap[i].guid.data4 == kExpectedAPFS.data4) {
			assert(strcmp(kTypeMap[i].type, "Apple APFS") == 0);
			found = true;
			break;
		}
	}
	assert(found);

	printf("PASS: TestAppleAPFSGuid\n");
}

}	// namespace


int
main()
{
	TestOpenDirAndReadDir();
	TestOpenReadEofAndRelease();
	TestReadLink();
	TestReplyXattr();
	TestAppleAPFSGuid();

	printf("ALL FUSELowLevelTest CHECKS PASSED\n");
	return 0;
}
