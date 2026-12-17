/*
 * Copyright (c) 2026, Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * sh_software.c — SoftwareInstall and SoftwareRemove: Software.app's apps
 * for This computer (/Local) and Network (/Network) (nextbsd/apps-software#4).
 *
 * Software builds an app as the user, as always, and installs it with
 * `gmake install DESTDIR=<staging> GNUSTEP_INSTALLATION_DOMAIN=LOCAL` (or
 * NETWORK): the staging folder then holds Local/Applications/<App>.app and
 * whatever libraries it installs under Local/Library. SoftwareInstall
 * copies that tree into /Local (or /Network), owned by root, and nothing
 * else:
 *
 *   - the staging folder and everything in it must belong to the caller,
 *     so root never copies a file the caller couldn't read;
 *   - it's read with openat(2) and O_NOFOLLOW from a descriptor, never by
 *     path, so a link swapped in during the copy isn't followed;
 *   - only these parts of the domain are written: Applications (a bundle
 *     directly in it) and Library/{Libraries, Headers, Frameworks,
 *     Bundles, Tools, Documentation, ApplicationSupport, Services, WebKit
 *     (WebKit's GStreamer plugins, which Browser needs)}, never
 *     Preferences, LaunchDaemons or the like;
 *   - links are copied as links, and only ones that stay inside the
 *     domain (a framework's ../Frameworks/X.framework/Headers is fine);
 *   - the whole tree is checked first and nothing is written unless all
 *     of it passes; then files are written to a temporary name and renamed
 *     into place, an app bundle as a whole (the new one beside the old,
 *     then swapped), so an update never leaves half an app. The copy checks
 *     every file again as it reads it.
 *
 * SoftwareRemove removes /Local/Applications/<App>.app (or /Network's): a
 * bundle directly in it, never a link, and the links gnustep-make made to
 * it in Library/Tools. Libraries stay.
 *
 * Right: org.nextbsd.settings.software (an administrator).
 */
#include <sys/types.h>
#include <sys/stat.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "SettingsHelper.h"

#define	COPY_BUF	(64 * 1024)
#define	MAX_DEPTH	32

/* The parts of a domain an app's install may write. */
static const char *const allowed[] = {
	"Applications",
	"Library/Libraries",
	"Library/Headers",
	"Library/Frameworks",
	"Library/Bundles",
	"Library/Tools",
	"Library/Documentation",
	"Library/ApplicationSupport",
	"Library/Services",
	"Library/WebKit",
	NULL
};

static const char *
domain_name(int location)
{
	switch (location) {
	case SH_SOFTWARE_LOCAL:
		return ("Local");
	case SH_SOFTWARE_NETWORK:
		return ("Network");
	default:
		return (NULL);
	}
}

/* Is rel (no leading slash) one of the allowed parts, or a parent of one
   (so the walk may go into it), or inside one? */
static bool
rel_allowed(const char *rel, bool *inside)
{
	size_t n = strlen(rel);
	int i;

	*inside = false;
	if (n == 0 || strcmp(rel, "Library") == 0)
		return (true);
	for (i = 0; allowed[i] != NULL; i++) {
		size_t a = strlen(allowed[i]);

		if (n == a && strcmp(rel, allowed[i]) == 0)
			return (true);
		if (n > a && strncmp(rel, allowed[i], a) == 0 && rel[a] == '/') {
			*inside = true;
			return (true);
		}
	}
	return (false);
}

/* A name in a directory: not empty, ".", ".." or containing '/'. */
static bool
plain_name(const char *name)
{
	return (name[0] != '\0' && strcmp(name, ".") != 0 &&
	    strcmp(name, "..") != 0 && strchr(name, '/') == NULL);
}

/*
 * A link the app may keep: one that stays inside the domain. Framework
 * installs link Library/Headers/TimeUI to ../Frameworks/TimeUI.framework/
 * Headers, and may link absolutely to /Local/...; both are fine. The
 * target is resolved by name from the link's folder (dir, the link's
 * folder's path in the domain, "" at its top): ".." may not climb above
 * the domain, and an absolute target must be in it ("/Local/...").
 */
static bool
safe_link(const char *domain, const char *dir, const char *target)
{
	char path[2048];
	const char *p;
	size_t depth = 0, dl = strlen(domain);

	if (target[0] == '\0')
		return (false);
	if (target[0] == '/') {
		/* "/Local/..." with the rest checked as from the top */
		if (strncmp(target + 1, domain, dl) != 0 ||
		    (target[1 + dl] != '/' && target[1 + dl] != '\0'))
			return (false);
		target += 1 + dl;
		while (*target == '/')
			target++;
		dir = "";
	}
	(void)snprintf(path, sizeof(path), "%s%s%s", dir, dir[0] ? "/" : "",
	    target);
	for (p = path; *p != '\0';) {
		const char *slash = strchr(p, '/');
		size_t n = slash != NULL ? (size_t)(slash - p) : strlen(p);

		if (n == 2 && p[0] == '.' && p[1] == '.') {
			if (depth == 0)
				return (false);
			depth--;
		} else if (n > 0 && !(n == 1 && p[0] == '.'))
			depth++;
		if (slash == NULL)
			break;
		p = slash + 1;
	}
	return (true);
}

/* The directory `name` in dfd, made if it isn't there; never a link. */
static int
dest_dir(int dfd, const char *name)
{
	struct stat st;
	int fd;

	if (mkdirat(dfd, name, 0755) != 0 && errno != EEXIST)
		return (-1);
	if (fstatat(dfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0 ||
	    !S_ISDIR(st.st_mode)) {
		errno = ENOTDIR;
		return (-1);
	}
	fd = openat(dfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	return (fd);
}

/* Copy the regular file `name` from sfd to dfd, by a temporary name. */
static int
copy_file(int sfd, int dfd, const char *name, const struct stat *sst)
{
	char tmp[MAXNAMLEN + 16];
	char *buf;
	ssize_t r;
	int in, out, rc = -1;
	mode_t mode = (sst->st_mode & 0111) != 0 ? 0755 : 0644;
	struct stat st;

	in = openat(sfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (in < 0)
		return (-1);
	/* the file opened is the one that was checked */
	if (fstat(in, &st) != 0 || !S_ISREG(st.st_mode) ||
	    st.st_uid != sst->st_uid || st.st_ino != sst->st_ino) {
		(void)close(in);
		errno = EPERM;
		return (-1);
	}
	(void)snprintf(tmp, sizeof(tmp), ".sh-new.%s", name);
	(void)unlinkat(dfd, tmp, 0);
	out = openat(dfd, tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
	    O_CLOEXEC, mode);
	if (out < 0) {
		(void)close(in);
		return (-1);
	}
	if ((buf = malloc(COPY_BUF)) == NULL)
		goto done;
	while ((r = read(in, buf, COPY_BUF)) > 0)
		if (write(out, buf, (size_t)r) != r)
			goto done;
	if (r < 0)
		goto done;
	if (fchmod(out, mode) != 0)
		goto done;
	if (close(out) != 0) {
		out = -1;
		goto done;
	}
	out = -1;
	if (renameat(dfd, tmp, dfd, name) != 0)
		goto done;
	rc = 0;
done:
	free(buf);
	if (out >= 0)
		(void)close(out);
	(void)close(in);
	if (rc != 0)
		(void)unlinkat(dfd, tmp, 0);
	return (rc);
}

static int
copy_link(const char *domain, const char *dir, int sfd, int dfd,
    const char *name)
{
	char target[1024], tmp[MAXNAMLEN + 16];
	ssize_t n;

	n = readlinkat(sfd, name, target, sizeof(target) - 1);
	if (n < 0)
		return (-1);
	target[n] = '\0';
	if (!safe_link(domain, dir, target)) {
		errno = EPERM;
		return (-1);
	}
	(void)snprintf(tmp, sizeof(tmp), ".sh-new.%s", name);
	(void)unlinkat(dfd, tmp, 0);
	if (symlinkat(target, dfd, tmp) != 0)
		return (-1);
	if (renameat(dfd, tmp, dfd, name) != 0) {
		(void)unlinkat(dfd, tmp, 0);
		return (-1);
	}
	return (0);
}

/* Remove the tree at dfd/name (a link or file is unlinked). */
static void
remove_at(int dfd, const char *name)
{
	struct stat st;
	DIR *d;
	struct dirent *e;
	int fd;

	if (fstatat(dfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0)
		return;
	if (!S_ISDIR(st.st_mode)) {
		(void)unlinkat(dfd, name, 0);
		return;
	}
	fd = openat(dfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fd >= 0 && (d = fdopendir(fd)) != NULL) {
		while ((e = readdir(d)) != NULL)
			if (plain_name(e->d_name))
				remove_at(dirfd(d), e->d_name);
		(void)closedir(d);
	} else if (fd >= 0)
		(void)close(fd);
	(void)unlinkat(dfd, name, AT_REMOVEDIR);
}

struct walk {
	uid_t	owner;		/* every source file's */
	bool	check;		/* the first pass: look, write nothing */
	const char *domain;	/* "Local" or "Network" */
	int	errors;
	char	what[256];	/* the first problem, for the log */
};

static void
problem(struct walk *w, const char *rel, const char *why)
{
	if (w->errors++ == 0)
		(void)snprintf(w->what, sizeof(w->what), "%s: %s", rel, why);
}

/* Copy the contents of sfd into dfd; rel is sfd's path in the domain. */
static void
copy_tree(struct walk *w, int sfd, int dfd, const char *rel, int depth)
{
	DIR *d;
	struct dirent *e;
	int dup_fd;

	if (depth > MAX_DEPTH) {
		problem(w, rel, "too deep");
		return;
	}
	/* a description of its own: a dup() would share the read position,
	   and the copy pass would find the check pass's directory read */
	if ((dup_fd = openat(sfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0 ||
	    (d = fdopendir(dup_fd)) == NULL) {
		if (dup_fd >= 0)
			(void)close(dup_fd);
		problem(w, rel, strerror(errno));
		return;
	}
	while ((e = readdir(d)) != NULL) {
		char sub[1024];
		struct stat st;
		bool inside;

		if (!plain_name(e->d_name))
			continue;
		(void)snprintf(sub, sizeof(sub), "%s%s%s", rel,
		    rel[0] != '\0' ? "/" : "", e->d_name);
		if (fstatat(sfd, e->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
			problem(w, sub, strerror(errno));
			continue;
		}
		if (st.st_uid != w->owner) {
			problem(w, sub, "not the caller's");
			continue;
		}
		if (!rel_allowed(sub, &inside)) {
			problem(w, sub, "outside what an app may install");
			continue;
		}
		if (w->check) {
			if (S_ISDIR(st.st_mode)) {
				int s2 = openat(sfd, e->d_name, O_RDONLY |
				    O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

				if (s2 < 0) {
					problem(w, sub, strerror(errno));
					continue;
				}
				copy_tree(w, s2, -1, sub, depth + 1);
				(void)close(s2);
			} else if (!inside)
				problem(w, sub, "not in an app's folders");
			else if (S_ISLNK(st.st_mode)) {
				char target[1024];
				ssize_t n = readlinkat(sfd, e->d_name, target,
				    sizeof(target) - 1);

				if (n < 0)
					problem(w, sub, strerror(errno));
				else {
					target[n] = '\0';
					if (!safe_link(w->domain, rel,
					    target))
						problem(w, sub,
						    "a link out of the app");
				}
			} else if (!S_ISREG(st.st_mode))
				problem(w, sub, "not a file, folder or link");
			continue;
		}
		if (S_ISDIR(st.st_mode)) {
			int s2, d2;

			/* A bundle straight in Applications: built beside the
			   old one, then swapped in whole. */
			if (strcmp(rel, "Applications") == 0) {
				char newname[MAXNAMLEN + 16];
				char oldname[MAXNAMLEN + 16];

				(void)snprintf(newname, sizeof(newname),
				    ".sh-new.%s", e->d_name);
				(void)snprintf(oldname, sizeof(oldname),
				    ".sh-old.%s", e->d_name);
				remove_at(dfd, newname);
				remove_at(dfd, oldname);
				s2 = openat(sfd, e->d_name, O_RDONLY |
				    O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
				d2 = s2 >= 0 ? dest_dir(dfd, newname) : -1;
				if (s2 < 0 || d2 < 0) {
					problem(w, sub, strerror(errno));
					if (s2 >= 0)
						(void)close(s2);
					continue;
				}
				copy_tree(w, s2, d2, sub, depth + 1);
				(void)close(s2);
				(void)close(d2);
				if (w->errors != 0) {
					remove_at(dfd, newname);
					continue;
				}
				(void)renameat(dfd, e->d_name, dfd, oldname);
				if (renameat(dfd, newname, dfd, e->d_name) != 0) {
					problem(w, sub, strerror(errno));
					(void)renameat(dfd, oldname, dfd,
					    e->d_name);
					remove_at(dfd, newname);
					continue;
				}
				remove_at(dfd, oldname);
				continue;
			}
			s2 = openat(sfd, e->d_name, O_RDONLY | O_DIRECTORY |
			    O_NOFOLLOW | O_CLOEXEC);
			d2 = s2 >= 0 ? dest_dir(dfd, e->d_name) : -1;
			if (s2 < 0 || d2 < 0) {
				problem(w, sub, strerror(errno));
				if (s2 >= 0)
					(void)close(s2);
				continue;
			}
			copy_tree(w, s2, d2, sub, depth + 1);
			(void)close(s2);
			(void)close(d2);
		} else if (!inside) {
			/* only folders at the top: Applications, Library/... */
			problem(w, sub, "not in an app's folders");
		} else if (S_ISREG(st.st_mode)) {
			if (copy_file(sfd, dfd, e->d_name, &st) != 0)
				problem(w, sub, strerror(errno));
		} else if (S_ISLNK(st.st_mode)) {
			if (copy_link(w->domain, rel, sfd, dfd,
			    e->d_name) != 0)
				problem(w, sub, errno == EPERM ?
				    "a link out of the app" : strerror(errno));
		} else
			problem(w, sub, "not a file, folder or link");
	}
	(void)closedir(d);
}

int
sh_software_install(uid_t caller, const char *staging, int location)
{
	const char *domain = domain_name(location);
	char root[64];
	struct stat st;
	struct walk w;
	int sfd, top, dfd;

	if (domain == NULL || staging[0] != '/')
		return (SH_ERR_INVALID);
	sfd = open(staging, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (sfd < 0)
		return (SH_ERR_INVALID);
	if (fstat(sfd, &st) != 0 || st.st_uid != caller) {
		(void)close(sfd);
		return (SH_ERR_DENIED);
	}
	/* <staging>/Local (or Network): what gmake's DESTDIR install made */
	top = openat(sfd, domain, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC);
	(void)close(sfd);
	if (top < 0)
		return (SH_ERR_INVALID);
	if (fstat(top, &st) != 0 || st.st_uid != caller) {
		(void)close(top);
		return (SH_ERR_DENIED);
	}
	(void)snprintf(root, sizeof(root), "/%s", domain);
	dfd = open(root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (dfd < 0) {
		(void)close(top);
		sh_log("SoftwareInstall: %s: %s", root, strerror(errno));
		return (SH_ERR_UNSUPPORTED);
	}
	memset(&w, 0, sizeof(w));
	w.owner = caller;
	w.domain = domain;
	w.check = true;
	copy_tree(&w, top, -1, "", 0);
	if (w.errors == 0) {
		w.check = false;
		copy_tree(&w, top, dfd, "", 0);
	}
	(void)close(top);
	(void)close(dfd);
	if (w.errors != 0) {
		sh_log("SoftwareInstall into %s: %d problem(s), first %s",
		    root, w.errors, w.what);
		return (SH_ERR_FAILED);
	}
	return (SH_OK);
}

/* gnustep-make links an app's executable into Library/Tools
   ("../../Applications/AClock.app/AClock"): those links go with the app.
   Only links, only ones into this bundle. */
static void
remove_tool_links(const char *domain, const char *bundle)
{
	char tools[64], prefix[MAXNAMLEN + 32], target[1024];
	DIR *d;
	struct dirent *e;
	ssize_t n;
	int fd;

	(void)snprintf(tools, sizeof(tools), "/%s/Library/Tools", domain);
	(void)snprintf(prefix, sizeof(prefix), "../../Applications/%s/", bundle);
	fd = open(tools, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0 || (d = fdopendir(fd)) == NULL) {
		if (fd >= 0)
			(void)close(fd);
		return;
	}
	while ((e = readdir(d)) != NULL) {
		if (!plain_name(e->d_name))
			continue;
		n = readlinkat(dirfd(d), e->d_name, target, sizeof(target) - 1);
		if (n < 0)
			continue;	/* not a link */
		target[n] = '\0';
		if (strncmp(target, prefix, strlen(prefix)) == 0)
			(void)unlinkat(dirfd(d), e->d_name, 0);
	}
	(void)closedir(d);
}

int
sh_software_remove(const char *name, int location)
{
	const char *domain = domain_name(location);
	char apps[64];
	size_t n = strlen(name);
	struct stat st;
	int dfd;

	if (domain == NULL || !plain_name(name) || name[0] == '.' ||
	    n < 5 || strcmp(name + n - 4, ".app") != 0)
		return (SH_ERR_INVALID);
	(void)snprintf(apps, sizeof(apps), "/%s/Applications", domain);
	dfd = open(apps, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (dfd < 0)
		return (SH_ERR_INVALID);
	if (fstatat(dfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0 ||
	    !S_ISDIR(st.st_mode)) {
		(void)close(dfd);
		return (SH_ERR_INVALID);
	}
	remove_at(dfd, name);
	n = fstatat(dfd, name, &st, AT_SYMLINK_NOFOLLOW) == 0;
	(void)close(dfd);
	if (!n)
		remove_tool_links(domain, name);
	return (n ? SH_ERR_FAILED : SH_OK);
}
