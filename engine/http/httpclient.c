#include "quakedef.h"

#include "netinc.h"
#include "fs.h"

#if defined(WEBCLIENT)
static struct dl_download *activedownloads;

#if defined(FTE_TARGET_WEB)

vfsfile_t *FSWEB_OpenTempHandle(int f);

static void DL_Cancel(struct dl_download *dl)
{
	//FIXME: clear out the callbacks somehow
	dl->ctx = NULL;
}
static void DL_OnLoad(void *c, int buf)
{
	//also fires from 404s.
	struct dl_download *dl = c;
	vfsfile_t *tempfile = FSWEB_OpenTempHandle(buf);
	//make sure the file is 'open'.
	if (!dl->file)
	{
		if (*dl->localname)
		{
			FS_CreatePath(dl->localname, dl->fsroot);
			dl->file = FS_OpenVFS(dl->localname, "w+b", dl->fsroot);
		}
		else
		{
			dl->file = tempfile;
			tempfile = NULL;
		}
	}

	if (dl->file)
	{
		dl->status = DL_FINISHED;
		if (tempfile)
		{
			qofs_t datasize = VFS_GETLEN(tempfile);
			char *data = malloc(datasize);	//grab a temp buffer so we can do the entire file at once...
			if (!data)
				dl->status = DL_FAILED;
			else
			{
				VFS_READ(tempfile, data, datasize);

				VFS_WRITE(dl->file, data, datasize);
				if (dl->file->seekstyle < SS_PIPE)
					VFS_SEEK(dl->file, 0);

				free(data);
			}
		}
	}
	else
		dl->status = DL_FAILED;

	if (tempfile)
		VFS_CLOSE(tempfile);

	dl->replycode = 200;
}
static void DL_OnError(void *c, int ecode)
{
	struct dl_download *dl = c;
	//fires from cross-domain blocks, tls errors, etc.
	//anything which doesn't yield an http response (404 is NOT an error as far as js is aware).

	dl->replycode = ecode;
	Con_Printf(CON_WARNING"dl error(%i): %s\n", ecode, dl->url);
	dl->status = DL_FAILED;
}
static void DL_OnProgress(void *c, int position, int totalsize)
{
	struct dl_download *dl = c;

	dl->completed = position;
	dl->totalsize = totalsize;
}

//this becomes a poll function. the main thread will call this once a frame or so.
qboolean DL_Decide(struct dl_download *dl)
{
	const char *url = dl->redir;
	if (!*url)
		url = dl->url;

	if (dl->ctx)
	{
		if (dl->status == DL_FINISHED)
			return false;
		if (dl->status == DL_FAILED)
		{
			DL_Cancel(dl);
			return false;
		}
	}
	else if (dl->status == DL_PENDING)
	{
		dl->status = DL_ACTIVE;
		dl->abort = DL_Cancel;
		dl->ctx = dl;

		emscriptenfte_async_wget_data2(url, dl->postdata, dl->postlen, dl->postmimetype, dl, DL_OnLoad, DL_OnError, DL_OnProgress);
	}
	else if (dl->status == DL_ACTIVE)
	{	//canceled?
		dl->status = DL_FAILED;
		return false;
	}

	return true;
}
#else
qboolean DL_Decide(struct dl_download *dl);

/*
This file does one thing. Connects to servers and grabs the specified file. It doesn't do any uploading whatsoever. Live with it.
It doesn't use persistant connections.

*/

#define COOKIECOOKIECOOKIE
#ifdef COOKIECOOKIECOOKIE
typedef struct cookie_s
{
	struct cookie_s *next;
	char *domain;
	int secure;
	char *name;
	char *value;
} cookie_t;
static cookie_t *cookies;


//FTESurf: the jar is bounded (it grew with every new name any server sent, for the session): a cookie of more than
//COOKIE_MAXSIZE bytes, or a new one past COOKIE_MAXPERSERVER for its server or COOKIE_MAXTOTAL in all, is not stored.
#define COOKIE_MAXSIZE 4096		//RFC 6265's minimum per cookie
#define COOKIE_MAXPERSERVER 50	//...per domain
#define COOKIE_MAXTOTAL 300
static unsigned int cookie_count;

//set a specific cookie.
void Cookie_Feed(char *domain, int secure, char *name, char *value)
{
	cookie_t **link, *c;
	unsigned int sameserver = 0;
	Sys_LockMutex(com_resourcemutex);
	for(link = &cookies; (c=*link)!=NULL; link = &(*link)->next)
	{
		if (!strcmp(c->domain, domain) && c->secure == secure && !strcmp(c->name, name))
			break;
	}
	//delete it, if it exists, so we can create it anew.
	if (c)
	{
		*link = c->next;
		Z_Free(c);
		cookie_count--;
	}
	if (value && *value)
	{
		for (c = cookies; c; c = c->next)
			if (!strcmp(c->domain, domain) && c->secure == secure)
				sameserver++;
		if (strlen(name) + strlen(value) > COOKIE_MAXSIZE || sameserver >= COOKIE_MAXPERSERVER || cookie_count >= COOKIE_MAXTOTAL)
			value = NULL;
	}
	if (value && *value)
	{
//		Con_Printf("Setting cookie http%s://%s/ %s=%s\n", secure?"s":"", domain, name, value);
		c = Z_Malloc(sizeof(*c) + strlen(domain) + strlen(name) + strlen(value) + 3);
		c->domain = (char*)(c+1);
		strcpy(c->domain, domain);
		c->secure = secure;
		c->name = c->domain+strlen(c->domain)+1;
		strcpy(c->name, name);
		c->value = c->name+strlen(c->name)+1;
		strcpy(c->value, value);
		c->next = cookies;
		cookies = c;
		cookie_count++;
	}
	else
	{
//		Con_Printf("Deleted cookie http%s://%s/ %s\n", secure?"s":"", domain, name);
	}
	Sys_UnlockMutex(com_resourcemutex);
}

//just removes all the cookies it can.
void Cookie_Monster(void)
{
	cookie_t *c;
	while (cookies)
	{
		c = cookies;
		cookies = c->next;
		Z_Free(c);
	}
	cookie_count = 0;
}

//parses Set-Cookie: THISPARTONLY\r\n
//we don't support:
//domain) we don't have a list of public suffixes, like .co.uk, and thus cannot safely block dangerous super-cookies. thus we require the exact same host each time
//path) I'm going to call this an optimisation feature and not bother with it... hopefully there won't be too many sites that have sub-paths or third-party stuff... gah.
//httponly) irrelevant until we support javascript... which we don't.
//secure) assumed to be true. https:// vs http:// are thus completely independant. sorry.
//expires) gah, parsing time values sucks! plus we don't have persistent storage. All cookies are session cookies.
void Cookie_Parse(char *domain, int secure, char *line, char *end)
{
	char *e, *p, saveeq, saveend;
	while (*line == ' ' && line < end)
		line++;
	for (e = line; e < end; e++)
		if (*e == ';')
			end = e;

	for (e = line; e < end; e++)
		if (*e == '=')
			break;
	//FTESurf Patch 1965: no '=' is no cookie; the value stops before the line's \r; control characters are refused
	//(they would go back out in a Cookie line); and the line is restored, so the headers after it are still read.
	if (e == end)
		return;
	while (end > e+1 && (end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t'))
		end--;
	for (p = line; p < end; p++)
		if ((unsigned char)*p < ' ' || *p == 0x7f)
			return;

	saveeq = *e;
	saveend = *end;
	*e = 0;
	*end = 0;
	Cookie_Feed(domain, secure, line, e+1);
	*e = saveeq;
	*end = saveend;
}
//outputs a complete http line: Cookie: a=v1; b=v2\r\n
//FTESurf Patch 1965: everything written counts against buffersize; a cookie that doesn't fit is left out whole.
void Cookie_Regurgitate(char *domain, int secure, char *buffer, size_t buffersize)
{
	size_t used = 0;
	cookie_t *c;
	*buffer = 0;
	Sys_LockMutex(com_resourcemutex);
	for (c = cookies; c; c = c->next)
	{
		if (!strcmp(c->domain, domain) && c->secure == secure)
		{
			const char *lead = used?"; ":"Cookie: ";
			size_t llen = strlen(lead), nlen = strlen(c->name), vlen = strlen(c->value);

			if (llen + nlen + 1 + vlen + 3 > buffersize - used)	//and \r\n\0
				continue;
			memcpy(buffer + used, lead, llen);
			used += llen;
			memcpy(buffer + used, c->name, nlen);
			used += nlen;
			buffer[used++] = '=';
			memcpy(buffer + used, c->value, vlen);
			used += vlen;
		}
	}
	Sys_UnlockMutex(com_resourcemutex);

	if (used)
		memcpy(buffer + used, "\r\n", 3);
}
#endif

struct http_dl_ctx_s {
//	struct dl_download *dlctx;

	vfsfile_t *stream;
	SOCKET sock;	//so we can wait on it when multithreaded.

	char *buffer;

	char server[128];
	qboolean secure;

	size_t bufferused;
	size_t bufferlen;

	size_t totalreceived;	//useful when we're just dumping to a file.

	struct vfsfile_s *file;	//if gzipping, this is a temporary file. we'll write to the real file from this after the transfer is complete.
	qboolean gzip;
	struct httpdecodelimit_s *decodelimit;	//FTESurf: between the gzip decoder and dl->file
	qboolean chunking;
	qboolean lastchunk;	//FTESurf Patch 1965: the zero-size chunk arrived
	unsigned int continues;	//FTESurf: "100" replies so far
	size_t chunksize;
	size_t chunked;

	enum {HC_REQUESTING, HC_GETTINGHEADER, HC_GETTING} state;

	size_t contentlength;
};
#define HTTP_MAXHEADERS (256*1024)	//FTESurf Patch 1965: when dl->headerlimit is 0 (Chromium's limit)
#define HTTP_MAXCHUNKLINE 4096		//FTESurf Patch 1965: chunk-size line, or text between a chunk and its \n

//FTESurf: a gzip reply's decoded bytes count against dl->sizelimit as its wire bytes do: past it the write fails and
//the download with it (was unlimited: a small reply could decode to any size).
typedef struct httpdecodelimit_s
{
	vfsfile_t pub;
	vfsfile_t *out;
	size_t written, limit;
	qboolean over;
} httpdecodelimit_t;
#ifdef AVAIL_GZDEC
static int QDECL HTTP_DecodeLimit_Write(vfsfile_t *f, const void *buffer, int len)
{
	httpdecodelimit_t *l = (httpdecodelimit_t*)f;
	if (len < 0 || l->over || (size_t)len > l->limit - l->written)
	{
		l->over = true;
		return -1;
	}
	l->written += len;
	return VFS_WRITE(l->out, buffer, len);
}
static qboolean QDECL HTTP_DecodeLimit_Close(vfsfile_t *f)
{	//the connection frees it; never closes dl->file
	return true;
}
#endif

void HTTP_Cleanup(struct dl_download *dl)
{
	struct http_dl_ctx_s *con = dl->ctx;
	dl->ctx = NULL;

	if (con)	//FTESurf Patch 1746: an upload whose compression failed has none yet
	{
		if (con->stream)
			VFS_CLOSE(con->stream);
		con->stream = NULL;
		if (con->decodelimit)
			con->decodelimit->over = true;	//dl->file may be closed already: closing the decoder writes nothing more to it
		if (con->gzip && con->file)
			VFS_CLOSE(con->file);	//FTESurf: a gzip decoder left open by a failed download (it leaked). any other con->file is dl->file, its owner's
		con->file = NULL;
		free(con->decodelimit);
		free(con->buffer);
		free(con);
	}

	dl->abort = NULL;
	dl->status = DL_PENDING;
	dl->completed = 0;
	dl->totalsize = 0;
}

//FTESurf Patch 1965: size_t (was int, so a large request body wrapped to a small buffer). False if the buffer can't
//grow: the old one is kept, and the caller fails the download.
static qboolean ExpandBuffer(struct http_dl_ctx_s *con, size_t quant)
{
	char *grown;
	if (quant > (size_t)-1 - con->bufferlen)
		return false;
	grown = realloc(con->buffer, con->bufferlen + quant);
	if (!grown)
		return false;
	con->buffer = grown;
	con->bufferlen += quant;
	return true;
}

//FTESurf Patch 1965: a Content-Length value up to the end of its line: digits with only spaces around them, in range.
static qboolean HTTP_ParseLength(const char *s, const char *end, size_t *out)
{	//FTESurf: also a comma-separated list whose values are all the same (RFC 9110 8.6); differing ones are refused
	const char *digits;
	size_t v, first = 0;
	qboolean have = false;
	for (;;)
	{
		v = 0;
		while (s < end && (*s == ' ' || *s == '\t'))
			s++;
		for (digits = s; s < end && *s >= '0' && *s <= '9'; s++)
		{
			if (v > ((size_t)-2 - (*s - '0')) / 10)
				return false;	//(size_t)-1 means none was given
			v = v*10 + (*s - '0');
		}
		if (s == digits || (have && v != first))
			return false;
		first = v;
		have = true;
		while (s < end && (*s == ' ' || *s == '\t' || *s == '\r'))
			s++;
		if (s == end)
			break;
		if (*s++ != ',')
			return false;
	}
	*out = first;
	return true;
}

//FTESurf Patch 1965: the \n ending chunk framing text that starts at `from`, looking past any NUL. NULL until it
//arrives; *bad when more than HTTP_MAXCHUNKLINE arrived without one.
static char *HTTP_ChunkLineEnd(struct http_dl_ctx_s *con, size_t from, qboolean *bad)
{
	char *nl = memchr(con->buffer + from, '\n', con->bufferused - from);
	if (!nl && con->bufferused - from > HTTP_MAXCHUNKLINE)
		*bad = true;
	return nl;
}

static int VFSError_To_HTTP(int vfserr)
{
	switch(vfserr)
	{
	case VFS_ERROR_TRYLATER:
		return 0;
	default:
	case VFS_ERROR_UNSPECIFIED:
		return 0;	//don't know, no reason given.
	case VFS_ERROR_REFUSED:
		return HTTP_REFUSED;
	case VFS_ERROR_EOF:
		return HTTP_EOF;
	case VFS_ERROR_DNSFAILURE:
		return HTTP_DNSFAILURE;
	case VFS_ERROR_WRONGCERT:
		return HTTP_MITM;
	case VFS_ERROR_UNTRUSTED:
		return HTTP_UNTRUSTED;
	}
}

#ifdef HAVE_EPOLL
#include <poll.h>
#endif
//FTESurf Patch 1963: the address a Location header leads to from `cur`. A path keeps cur's scheme, server and port;
//anything else replaces cur (DL_Decide accepts only http:// and https://). False when it does not fit: never
//shortened into another address. `out` may be `cur`.
static qboolean HTTP_RedirectAddress(char *out, size_t outsize, const char *cur, const char *location)
{
	size_t keep = 0, len = strlen(location);

	if (*location == '/')
	{
		const char *host = cur;
		if (!strnicmp(host, "https://", 8))
			host += 8;
		else if (!strnicmp(host, "http://", 7))
			host += 7;
		keep = (host - cur) + strcspn(host, "/?#");
	}
	if (keep + len >= outsize)
		return false;
	memmove(out, cur, keep);
	memcpy(out + keep, location, len + 1);
	return true;
}

static qboolean HTTP_DL_Work(struct dl_download *dl)
{
	struct http_dl_ctx_s *con = dl->ctx;
	char buffer[256];
	char Location[4096];
	char mimetype[256];
	char *nl;
	char *msg;
	int ammount;
	qboolean transfercomplete = false;
	qboolean badchunk = false;
	size_t headerlimit = dl->headerlimit?dl->headerlimit:HTTP_MAXHEADERS;	//FTESurf Patch 1965: headers that never end

#ifdef MULTITHREAD
	//if we're running in a thread, wait for some actual activity instead of busylooping like an moron.
	if (dl->threadctx)
	{
#ifdef HAVE_EPOLL
		struct pollfd fd;
		fd.fd = con->sock;
		fd.events = POLLIN;
		fd.revents = 0;
		if (con->state == HC_REQUESTING)
			fd.events |= POLLOUT;
		poll(&fd, 1, 0.1*1000);	//wake up when we can read OR write
		//note that https should wake up more often, but we don't want to wake up because we *can* write when we're reading without any need to write.
#else
		struct timeval timeout;
		fd_set	rdset, wrset;
		FD_ZERO(&wrset);
		FD_ZERO(&rdset);
		FD_SET(con->sock, &wrset); // network socket
		FD_SET(con->sock, &rdset); // network socket
		timeout.tv_sec = 0;
		timeout.tv_usec = 0.1*1000*1000;
		if (con->state == HC_REQUESTING)
			select(con->sock+1, &rdset, &wrset, NULL, &timeout);	//wake up when we can read OR write
		else
			select(con->sock+1, &rdset, NULL, NULL, &timeout);	//wake when we can read.
		//note that https should wake up more often, but we don't want to wake up because we *can* write when we're reading without any need to write.
#endif
	}
#endif

	switch(con->state)
	{
	case HC_REQUESTING:

		ammount = VFS_WRITE(con->stream, con->buffer, con->bufferused);
		if (!ammount)
			return true;
		if (ammount < 0)
		{
			dl->status = DL_FAILED;
			dl->replycode = VFSError_To_HTTP(ammount);
			return false;
		}

		con->bufferused -= ammount;
		memmove(con->buffer, con->buffer+ammount, con->bufferused);
		dl->postsent += ammount;
		if (!con->bufferused && dl->postfile && dl->postsent < dl->posttotal)
		{	//FTESurf Patch 1746: the file body, a buffer at a time
			//never past Content-Length, should the file have grown since
			int got = VFS_READ(dl->postfile, con->buffer, (int)min((qofs_t)min(con->bufferlen, 256*1024), dl->posttotal - dl->postsent));
			if (got <= 0)
			{
				dl->status = DL_FAILED;
				dl->replycode = 0;
				return false;
			}
			con->bufferused = got;
		}
		if (!con->bufferused)	//that's it, all sent.
		{
			con->state = HC_GETTINGHEADER;
			dl->postphase = 3;
		}
		break;

	case HC_GETTINGHEADER:
		if (con->bufferused >= headerlimit)
		{
			dl->status = DL_FAILED;
			return false;
		}
		if (con->bufferlen - con->bufferused < 1530 && !ExpandBuffer(con, 1530))
		{
			dl->status = DL_FAILED;
			return false;
		}

		ammount = con->bufferlen-con->bufferused-15;
		if (ammount > headerlimit-con->bufferused)
			ammount = headerlimit-con->bufferused;
		ammount = VFS_READ(con->stream, con->buffer+con->bufferused, ammount);
		if (!ammount)
			return true;
		if (ammount < 0)
		{
			dl->status = DL_FAILED;
			dl->replycode = VFSError_To_HTTP(ammount);
			return false;
		}

		con->bufferused+=ammount;
		con->buffer[con->bufferused] = '\0';
		//have we got the entire thing yet?

		msg = con->buffer;
		con->chunking = false;
		con->contentlength = -1;	//means unspecified
		con->gzip = false;
		*mimetype = 0;
		*Location = 0;
		if (strnicmp(msg, "HTTP/", 5))
		{	//FTESurf: pre version 1, or not HTTP at all: no status, so not a download that completed (it was taken as a
			//200 body, as was a first read shorter than "HTTP/")
			if (con->bufferused < 5 && !strnicmp(msg, "HTTP/", con->bufferused))
				break;	//only its first bytes so far
			Con_Printf("HTTP: %s: no status line in the reply\n", dl->url);
			dl->status = DL_FAILED;
			return false;
		}
		else
		{
			//check if the headers are complete or not
			qboolean hcomplete = false;
			while(*msg)
			{
				if (*msg == '\n')
				{
					if (msg[1] == '\n')
					{	//tut tut, not '\r'? that's not really allowed...
						msg+=2;
						hcomplete = true;
						break;
					}
					if (msg[1] == '\r' && msg[2] == '\n')
					{
						msg+=3;
						hcomplete = true;
						break;
					}
					msg++;
				}
				while (*msg == ' ' || *msg == '\t')
					msg++;

				nl = strchr(msg, '\n');
				if (!nl)
					break;//not complete, don't bother trying to parse it.
				msg = nl;
			}

			if (!hcomplete)
				break;//headers not complete. break out of switch

			//okay, they're complete, woot. we need to actually go through the headers now
			msg = con->buffer;
			while(*msg)
			{
				if (*msg == '\n')
				{
					if (msg[1] == '\n')
					{	//tut tut, not '\r'? that's not really allowed...
						msg+=2;
						break;
					}
					if (msg[1] == '\r' && msg[2] == '\n')
					{
						msg+=3;
						break;
					}
					msg++;
				}
				while (*msg == ' ' || *msg == '\t')
					msg++;

				nl = strchr(msg, '\n');
				if (!nl)
					break;//not complete, don't bother trying to parse it.

				if (!strnicmp(msg, "Content-Length:", 15))
				{	//FTESurf Patch 1965: was atoi; a value that isn't a size, or a second different one, fails
					size_t length;
					if (!HTTP_ParseLength(msg+15, nl, &length) || (con->contentlength != (size_t)-1 && con->contentlength != length))
					{
						Con_Printf("HTTP: bad Content-Length from %s\n", con->server);
						dl->status = DL_FAILED;
						return false;
					}
					con->contentlength = length;
				}
				else if (!strnicmp(msg, "Content-Type:", 13))
				{
					*nl = '\0';
					//don't worry too much about truncation. its not like we can really do much with fancy mime types anyway.
					COM_TrimString(msg+13, mimetype, sizeof(mimetype));
					*nl = '\n';
				}
				else if (!strnicmp(msg, "Location: ", 10))
				{
					*nl = '\0';
					if (!COM_TrimString(msg+10, Location, sizeof(Location)))
					{
						Con_Printf("HTTP Redirect: location too long\n");
						dl->status = DL_FAILED;
						return false;
					}
					*nl = '\n';
				}
				else if (!strnicmp(msg, "Content-Encoding:", 17))
				{
					if (dl->identityonly)
					{
						char encoding[64];
						*nl = 0;
						if (!COM_TrimString(msg+17, encoding, sizeof(encoding)) ||
							stricmp(encoding, "identity"))
						{
							dl->status = DL_FAILED;
							return false;
						}
						*nl = '\n';
					}
					else
					{
						char *chunk = strstr(msg, "gzip");
						if (chunk && chunk < nl)
							con->gzip = true;
					}
				}
				else if (!strnicmp(msg, "Transfer-Encoding:", 18))
				{
					char *chunk = strstr(msg, "chunked");
					/*Tiny identity-only replies reject transfer coding too:
					  incomplete chunk framing must not evade their bounds.*/
					if (dl->identityonly)
					{
						dl->status = DL_FAILED;
						return false;
					}
					if (chunk && chunk < nl)
						con->chunking = true;
				}
#ifdef COOKIECOOKIECOOKIE
				else if (!strnicmp(msg, "Set-Cookie: ", 12))
				{
					Cookie_Parse(con->server, con->secure, msg+12, nl);
				}
#endif
				msg = nl;
			}
			if (!hcomplete)
				break;//headers not complete. break out of switch

			ammount = msg - con->buffer;

			msg = COM_ParseOut(con->buffer, buffer, sizeof(buffer));
			msg = COM_ParseOut(msg, buffer, sizeof(buffer));
			if (!msg)
			{	//FTESurf Patch 1965: no status code (msg was used as text below)
				dl->status = DL_FAILED;
				return false;
			}

			dl->replycode = atoi(buffer);

			if (!stricmp(buffer, "100"))
			{	//http/1.1 servers can give this. We ignore it.
				if (++con->continues > 4)
				{	//FTESurf: one is normal; each was another header block (and its cookies) without end
					dl->status = DL_FAILED;
					return false;
				}
				con->bufferused -= ammount;
				memmove(con->buffer, con->buffer+ammount, con->bufferused);
				return true;
			}

			if (!stricmp(buffer, "301") || !stricmp(buffer, "302") || !stricmp(buffer, "303"))
			{
				char trimmed[256];
				nl = strchr(msg, '\n');
				if (nl)
					*nl = '\0';
				COM_TrimString(msg, trimmed, sizeof(trimmed));
				//FTESurf Patch 903: routine (the zone mirror answers 302 with a presigned R2 URL), so developer
				//only, and never the query string: a signed URL does not belong in a log a player pastes.
				{
					char shown[256];
					const char *q = strchr(Location, '?');
					Q_strncpyz(shown, Location, q ? min((int)sizeof(shown), (int)(q - Location) + 1) : (int)sizeof(shown));
					Con_DPrintf(S_COLOR_GRAY "%s: %s %s (%s%s)\n", dl->url, buffer, trimmed, shown, q ? "?..." : "");
				}
				if (!*Location)
				{
					Con_Printf("Server redirected to null location\n");
					return false;
				}
				else
				{
					if (dl->redircount++ > 10)
					{
						Con_Printf("HTTP: Recursive redirects\n");
						return false;
					}
					HTTP_Cleanup(dl);
					if (!strnicmp(*dl->redir?dl->redir:dl->url, "https://", 8) && !strnicmp(Location, "http://", 7))
					{	//FTESurf: a download that began encrypted stays so
						Con_Printf("HTTP: refusing a redirect from https to http\n");
						return false;
					}
					if (!HTTP_RedirectAddress(dl->redir, sizeof(dl->redir), *dl->redir?dl->redir:dl->url, Location))
					{
						Con_Printf("HTTP: redirect address too long\n");
						return false;
					}
					dl->poll = DL_Decide;
					dl->status = DL_PENDING;
				}
				return true;
			}

			if (stricmp(buffer, "200") && stricmp(buffer, "201") && stricmp(buffer, "202"))
			{
				nl = strchr(msg, '\n');
				if (!nl)
					return false;	//eh?
				if (nl>msg&&nl[-1] == '\r')
					nl--;
				*nl = '\0';
				//FTESurf Patch 1026: an optional game file the web mirror lacks falls back to the server.
#if defined(HAVE_CLIENT) && defined(DLLF_ALLOWWEB)
				if (dl->replycode == 404 && (dl->qdownload.flags & DLLF_ALLOWWEB) && !(dl->qdownload.flags & (DLLF_REQUIRED|DLLF_VERBOSE)))
					Con_DPrintf("%s: %s%s\n", dl->url, buffer, msg);
				else
#endif
					Con_Printf("%s: %s%s\n", dl->url, buffer, msg);
				return false;	//something went wrong.
			}

			if (con->contentlength != -1 && con->contentlength > dl->sizelimit)
			{
				char s1[32],s2[32];
				dl->replycode = 413;	//413 Payload Too Large 
				Con_Printf(CON_WARNING"Request exceeds size limit - %s (%s vs %s)\n", dl->url, FS_AbbreviateSize(s1,sizeof(s1),con->contentlength), FS_AbbreviateSize(s2,sizeof(s2),dl->sizelimit));
				return false;	//something went wrong.
			}

			con->bufferused -= ammount;

			dl->totalsize = con->contentlength;

			memmove(con->buffer, con->buffer+ammount, con->bufferused);
		}

		if (dl->notifystarted)
		{
			if (!dl->notifystarted(dl, *mimetype?mimetype:NULL))
			{
				dl->notifycomplete = NULL;
				dl->status = DL_FAILED;
				return false;
			}
		}


		if (!dl->file)
		{
			if (*dl->localname)
			{
				FS_CreatePath(dl->localname, dl->fsroot);
				dl->file = FS_OpenVFS(dl->localname, "w+b", dl->fsroot);
			}
			else
				dl->file = FS_OpenTemp();

			if (!dl->file)
			{
				if (*dl->localname)
					Con_Printf("HTTP: Couldn't open file \"%s\"\n", dl->localname);
				else
					Con_Printf("HTTP: Couldn't open temporary file\n");
				dl->status = DL_FAILED;
				return false;
			}
		}

		if (con->gzip)
		{
#ifdef AVAIL_GZDEC
			con->decodelimit = calloc(1, sizeof(*con->decodelimit));
			if (!con->decodelimit)
			{
				dl->status = DL_FAILED;
				return false;
			}
			con->decodelimit->pub.WriteBytes = HTTP_DecodeLimit_Write;
			con->decodelimit->pub.Close = HTTP_DecodeLimit_Close;
			con->decodelimit->pub.seekstyle = SS_UNSEEKABLE;
			con->decodelimit->out = dl->file;
			con->decodelimit->limit = dl->sizelimit;
			con->file = FS_GZ_WriteFilter(&con->decodelimit->pub, false, false);
#else
			Con_Printf("HTTP: no support for gzipped files \"%s\"\n", dl->localname);
			dl->status = DL_FAILED;
			return false;
#endif
		}
		else
			con->file = dl->file;
		con->state = HC_GETTING;
		dl->status = DL_ACTIVE;
		goto firstread;	//oh noes! an evil goto! this is the easiest way to avoid the 'return' here when no data follows a 0-byte download
	case HC_GETTING:
		if (con->bufferlen - con->bufferused < 1530 && !ExpandBuffer(con, 1530))
		{
			dl->status = DL_FAILED;
			return false;
		}

		ammount = VFS_READ(con->stream, con->buffer+con->bufferused, con->bufferlen-con->bufferused-1);
		if (ammount == 0)
			return true;	//no data yet
		else if (ammount < 0)
			ammount = 0;	//error (EOF?)

		con->bufferused+=ammount;

firstread:
		if (con->chunking)
		{
			//9\r\n
			//chunkdata\r\n
			//(etc)
			int trim;
			char *nl;
			con->buffer[con->bufferused] = '\0';
			for(;;)
			{	//work out as we go.
				if (con->chunksize)//we are trying to parse a chunk.
				{
					trim = con->bufferused - con->chunked;
					if (trim > con->chunksize)
						trim = con->chunksize;	//don't go into the next size field.

					if (con->chunksize == trim)
					{	//we need to find the next \n and trim it.
						nl = HTTP_ChunkLineEnd(con, con->chunked+trim, &badchunk);
						if (!nl)
							break;
						nl++;
						con->chunksize = 0;
						con->chunked += trim;

						//chop out the \r\n from the stream
						trim = nl - (con->buffer+con->chunked);
						memmove(con->buffer + con->chunked, nl, con->buffer+con->bufferused-nl+1);
						con->bufferused -= trim;
					}
					else
					{
						con->chunksize -= trim;
						con->chunked += trim;
					}

					if (!(con->bufferused - con->chunked))
						break;
				}
				else
				{
					size_t nextsize;
					char *digits = con->buffer+con->chunked, *end;
					nl = HTTP_ChunkLineEnd(con, con->chunked, &badchunk);
					if (!nl)
						break;
					while (*digits == ' ' || *digits == '\t')
						digits++;
					nextsize = strtoul(digits, &end, 16);	//it's hex.
					if (end == digits || (!(*digits >= '0' && *digits <= '9') && !((*digits|0x20) >= 'a' && (*digits|0x20) <= 'f')))
					{	//FTESurf Patch 1965: not a size (was read as 0, the last chunk)
						badchunk = true;
						break;
					}
					nl++;
					if (!nextsize) //eof. make sure we skip its \n too
					{
						con->lastchunk = true;
						nl = HTTP_ChunkLineEnd(con, nl - con->buffer, &badchunk);
						if (!nl)
							break;
						transfercomplete = true;
					}
					con->chunksize = nextsize;
					trim = nl - (con->buffer+con->chunked);
					memmove(con->buffer + con->chunked, nl, con->buffer+con->bufferused-nl+1);
					con->bufferused -= trim;
					if (transfercomplete)
						break;	//FTESurf Patch 1965: what follows the last chunk isn't read as more chunks
				}
			}
			if (badchunk)
			{
				Con_Printf("HTTP: bad chunked reply from %s\n", con->server);
				dl->status = DL_FAILED;
				return false;
			}

			con->totalreceived+=con->chunked;
			if (con->totalreceived > dl->sizelimit)
			{
				char s1[32],s2[32];
				dl->replycode = 413;	//413 Payload Too Large 
				Con_Printf(CON_WARNING"Request exceeds size limit - %s (%s vs %s)\n", dl->url, FS_AbbreviateSize(s1,sizeof(s1),con->totalreceived), FS_AbbreviateSize(s2,sizeof(s2),dl->sizelimit));
				return false;	//something went wrong.
			}
			if (con->file && con->chunked)	//we've got a chunk in the buffer
			{	//write it
				if (VFS_WRITE(con->file, con->buffer, con->chunked) != con->chunked)
				{
					if (con->decodelimit && con->decodelimit->over)
					{
						dl->replycode = 413;
						Con_Printf(CON_WARNING"Request exceeds size limit once decoded - %s\n", dl->url);
					}
					else
						Con_Printf("Write error whilst downloading %s\nDisk full?\n", dl->localname);
					return false;
				}

				//and move the unparsed chunk to the front.
				con->bufferused -= con->chunked;
				memmove(con->buffer, con->buffer+con->chunked, con->bufferused);
				con->chunked = 0;
			}
		}
		else
		{
			int chunk = con->bufferused;
			if (con->contentlength != -1 && chunk > con->contentlength-con->totalreceived)
				chunk = con->contentlength-con->totalreceived;

			con->totalreceived+=chunk;
			if (con->totalreceived > dl->sizelimit)
			{
				char s1[32], s2[32];
				dl->replycode = 413;	//413 Payload Too Large 
				Con_Printf(CON_WARNING"Request exceeds size limit - %s (%s vs %s)\n", dl->url, FS_AbbreviateSize(s1,sizeof(s1),con->totalreceived), FS_AbbreviateSize(s2,sizeof(s2),dl->sizelimit));
				return false;	//something went wrong.
			}
			if (con->file)	//we've got a chunk in the buffer
			{	//write it
				if (VFS_WRITE(con->file, con->buffer, chunk) != chunk)
				{
					if (con->decodelimit && con->decodelimit->over)
					{
						dl->replycode = 413;
						Con_Printf(CON_WARNING"Request exceeds size limit once decoded - %s\n", dl->url);
					}
					else
						Con_Printf("Write error whilst downloading %s\nDisk full?\n", dl->localname);
					return false;
				}

				//and move the unparsed chunk to the front.
				con->bufferused -= chunk;
				memmove(con->buffer, con->buffer+chunk, con->bufferused);	//FTESurf Patch 1965: was read from past the received data
			}
			if (con->totalreceived == con->contentlength)
				transfercomplete = true;
		}

		if (!ammount || transfercomplete)
		{	//server closed off the connection (or signalled eof/sent enough data).
			//if (ammount) then we can save off the connection for reuse.
			if (con->chunksize || (con->chunking && !con->lastchunk))
				dl->status = DL_FAILED;	//FTESurf Patch 1965: also a chunked reply that ended before its last chunk
			else
			{
#ifdef AVAIL_GZDEC
				if (con->gzip && con->file)
				{
					VFS_CLOSE(con->file);
					con->file = NULL;
				}
#endif
				if (con->decodelimit && con->decodelimit->over)
				{	//FTESurf: its last output went past the limit as the decoder closed
					dl->replycode = 413;
					dl->status = DL_FAILED;
				}
				else if (con->contentlength != -1 && con->totalreceived != con->contentlength)
					dl->status = DL_FAILED;	//file was truncated
				else
					dl->status = (dl->replycode == 200)?DL_FINISHED:DL_FAILED; 
			}
			return false;
		}
		dl->completed = con->totalreceived;

		break;
	}

	return true;
}

//FTESurf Patch 1965: an address after its scheme: copies the server name, returns the path. NULL rather than a shortened
//name or path: an empty name, one that doesn't fit, a path of pathsize or more, or control characters in either.
static const char *HTTP_SplitAddress(const char *url, char *server, size_t serversize, size_t pathsize)
{
	const char *slash = strchr(url, '/'), *p;
	size_t len = slash?(size_t)(slash - url):strlen(url);

	if (!len || len >= serversize || (slash && strlen(slash) >= pathsize))
		return NULL;
	for (p = url; *p; p++)
		if ((unsigned char)*p < ' ' || *p == 0x7f)
			return NULL;
	memcpy(server, url, len);
	server[len] = 0;
	return slash?slash:"/";
}

void HTTPDL_Establish(struct dl_download *dl)
{
	struct http_dl_ctx_s *con;
	qboolean https = false;

	if (dl->postfile && dl->postgzip)
	{	//FTESurf Patch 1746: compressed whole first, so the length is known; before connecting, so no socket idles
		qboolean zok = false;
		qofs_t zlen = 0;
#ifdef AVAIL_GZDEC
		vfsfile_t *tmp = FS_OpenTemp();
		dl->postphase = 1;
		dl->posttotal = dl->postfilelen;
		dl->postsent = 0;
		if (tmp)
			zok = FS_GZ_CompressFile(dl->postfile, tmp, dl->postfilelen, &dl->postsent, &zlen) && VFS_SEEK(tmp, 0);
		VFS_CLOSE(dl->postfile);
		dl->postfile = tmp;
		dl->postgzip = false;
#endif
		if (!zok)
		{
			dl->status = DL_FAILED;
			return;
		}
		dl->postfilelen = zlen;
	}

#ifdef COOKIECOOKIECOOKIE
	char cookies[8192];
#else
	char *cookies = "";
#endif
	const char *uri;
	char auth[256] = "";
	const char *url = dl->redir;
	if (!*url)
		url = dl->url;

	if (!strnicmp(url, "https://", 8))
	{
		url+=8;
		https = true;
	}
	else if (!strnicmp(url, "http://", 7))
		url+=7;

	con = malloc(sizeof(*con));
	if (!con)
	{
		dl->status = DL_FAILED;
		return;
	}
	memset(con, 0, sizeof(*con));

	uri = HTTP_SplitAddress(url, con->server, sizeof(con->server), MAX_OSPATH);
	if (!uri)
	{
		Con_Printf("HTTP: refused address (empty, too long, or control characters)\n");
		free(con);
		dl->status = DL_FAILED;
		return;
	}

	dl->ctx = con;
	dl->abort = HTTP_Cleanup;

	dl->status = DL_RESOLVING;

	con->sock = INVALID_SOCKET;
	con->stream = NULL;
	con->secure = false;
#ifndef HAVE_SSL
	if (!https)
#endif
	{
		netadr_t adr = {0};
		//fixme: support more than one address possibility?
		//https uses a different default port
		if (NET_StringToAdr2(con->server, https?443:80, &adr, 1, NULL))
			con->sock = TCP_OpenStream(&adr, *dl->redir?dl->redir:dl->url);
		con->stream = FS_WrapTCPSocket(con->sock, true, con->server);
		if (!con->stream)
		{
			dl->status = DL_FAILED;
			return;
		}
	}
#ifdef HAVE_SSL
	if (https)
	{
		//https has an extra ssl/tls layer between tcp and http.
		con->stream = FS_OpenSSL(con->server, con->stream, false);
		con->secure = true;
	}
#endif
	if (!con->stream)
	{
		dl->status = DL_FAILED;
		return;
	}
#ifdef COOKIECOOKIECOOKIE
	Cookie_Regurgitate(con->server, con->secure, cookies, sizeof(cookies));
#endif
	//FTESurf Patch 2398: the credential goes to the url it was made for, never to a redirect's target
	if (dl->authorization && !*dl->redir)
		Q_snprintfz(auth, sizeof(auth), "Authorization: %s\r\n", dl->authorization);
	if (dl->postdata || dl->postfile)
	{
		size_t head = 1024 + strlen(uri) + strlen(con->server) + strlen(cookies) + strlen(auth) + strlen(dl->postmimetype);
		const char *m;
		for (m = dl->postmimetype; *m; m++)
			if ((unsigned char)*m < ' ' || *m == 0x7f)
			{	//FTESurf: it goes into the request as a header value (uri_post's mimetype is csprogs text)
				Con_Printf("HTTP: refused content type (control characters)\n");
				dl->status = DL_FAILED;
				return;
			}
		if (dl->postlen > (size_t)-1 - head || !ExpandBuffer(con, head + dl->postlen))
		{
			dl->status = DL_FAILED;
			return;
		}
		Q_snprintfz(con->buffer, con->bufferlen,
			"POST %s HTTP/1.1\r\n"
			"Host: %s\r\n"
			/*Cookie:*/ "%s"
			/*Authorization:*/ "%s"
			"Content-Length: %u\r\n"
			"Content-Type: %s\r\n"
			"Connection: close\r\n"
#ifdef AVAIL_GZDEC
			"Accept-Encoding: %s\r\n"
#endif
			"User-Agent: "FULLENGINENAME"\r\n"
			"\r\n", uri, con->server, cookies, auth, (unsigned int)(dl->postlen + dl->postfilelen), dl->postmimetype
#ifdef AVAIL_GZDEC
			, dl->identityonly ? "identity" : "gzip"
#endif
			);
		con->bufferused = strlen(con->buffer);
		if (dl->postlen > con->bufferlen - con->bufferused)
		{
			dl->status = DL_FAILED;
			return;
		}
		if (dl->postlen)
			memcpy(con->buffer + con->bufferused, dl->postdata, dl->postlen);
		con->bufferused += dl->postlen;
		dl->postsent = 0;
		dl->posttotal = con->bufferused + dl->postfilelen;
		dl->postphase = 2;
		if (dl->postfile && con->bufferlen < 256*1024 && !ExpandBuffer(con, 256*1024))
		{
			dl->status = DL_FAILED;
			return;
		}
	}
	else
	{
		if (!ExpandBuffer(con, 512*1024))
		{
			dl->status = DL_FAILED;
			return;
		}
		Q_snprintfz(con->buffer, con->bufferlen,
			"GET %s HTTP/1.1\r\n"
			"Host: %s\r\n"
			/*Cookie:*/ "%s"
			/*Authorization:*/ "%s"
			"Connection: close\r\n"			//theoretically, this is not needed. but as our code will basically do it anyway, it might as well be here FIXME: implement connection reuse.
#ifdef AVAIL_GZDEC
			"Accept-Encoding: gzip\r\n"
#endif
			"User-Agent: "FULLENGINENAME"\r\n"
			"\r\n", uri, con->server, cookies, auth);
		con->bufferused = strlen(con->buffer);
	}
	con->contentlength = -1;
}

qboolean HTTPDL_Poll(struct dl_download *dl)
{
	/*failed previously*/
	if (dl->status == DL_FAILED)
		return false;
	/*done already: HTTP_CL_Think polls once more after a download thread ended*/
	if (dl->status == DL_FINISHED)
		return false;

	if (!dl->ctx)
	{
		HTTPDL_Establish(dl);
		if (dl->status == DL_FAILED)
		{
			HTTP_Cleanup(dl);
			dl->status = DL_FAILED;
			return false;
		}
	}

	if (dl->ctx)
	{
		if (!HTTP_DL_Work(dl))
			if (dl->status != DL_FINISHED)
				dl->status = DL_FAILED;
		if (dl->status == DL_FAILED)
		{
			HTTP_Cleanup(dl);
			dl->status = DL_FAILED;
			return false;
		}
		if (dl->status == DL_FINISHED)
			return false;
	}

	return true;
}

/*
//decode a base64 byte to a 0-63 value. Cannot cope with =.
static unsigned int Base64_DecodeByte(char byt)
{
    if (byt >= 'A' && byt <= 'Z')
        return (byt-'A') + 0;
    if (byt >= 'a' && byt <= 'z')
        return (byt-'a') + 26;
    if (byt >= '0' && byt <= '9')
        return (byt-'0') + 52;
    if (byt == '+')
        return 62;
    if (byt == '/')
        return 63;
    return -1;
}
//FIXME: we should be able to skip whitespace.
static int Base64_Decode(char *out, int outlen, char **srcout, int *srclenout)
{
	int len = 0;
	unsigned int result;

	char *src = *srcout;
	int srclen = *srclenout;

	//4 input chars give 3 output chars
	while(srclen >= 4)
	{
		if (len+3 > outlen)
		{
			//ran out of space in the output buffer
			*srcout = src;
			*srclenout = srclen;
			return len;
		}
		result = Base64_DecodeByte(src[0])<<18;
		result |= Base64_DecodeByte(src[1])<<12;
		out[len++] = (result>>16)&0xff;
		if (src[2] != '=')
		{
			result |= Base64_DecodeByte(src[2])<<6;
			out[len++] = (result>>8)&0xff;
			if (src[3] != '=')
			{
				result |= Base64_DecodeByte(src[3])<<0;
				out[len++] = (result>>0)&0xff;
			}
		}
		if (result & 0xff000000)
			return 0;	//some kind of invalid char

		src += 4;
		srclen -= 4;
	}

	//end of string
	*srcout = src;
	*srclenout = srclen;

	//some kind of error
	if (srclen)
	{
		if (srclen != 1 || *src)
			return 0;
	}
	
	return len;
}

qboolean DataScheme_Decode(struct dl_download *dl)
{
	char block[8192];
	int remaining, blocksize;
	char mimetype[256];
	char baseval[256];
	char charsetval[256];
	char *url;
	char *data;
	char *charset;
	char *base;
	//failed previously
	if (dl->status == DL_FAILED)
		return false;

	//data:[<MIME-type>][;charset=<encoding>][;base64],<data>

	*mimetype = 0;
	*baseval = 0;
	*charsetval = 0;

	url = dl->url;
	if (!strncmp(url, "data:", 5))
		url+=5;	//should always match
	data = strchr(url, ',');
	if (!data)
		return false;
	charset = memchr(url, ';', data-url);
	if (charset)
	{
		base = memchr(charset+1, ';', data-charset);
		if (base)
		{
			if (data-(base+1) >= sizeof(baseval))
				return false;
			memcpy(baseval, base+1, data-(base+1));
			baseval[data-(base+1)] = 0;
		}
		else
			base = data;
		if (base-(charset+1) >= sizeof(charsetval))
			return false;
		memcpy(charsetval, charset+1, base-(charset+1));
		charsetval[base-(charset+1)] = 0;

		if (!strchr(charsetval, '='))
		{
			strcpy(baseval, charsetval);
			*charsetval = 0;
		}
	}
	else
		charset = data;
	if (charset-(url) >= sizeof(charsetval))
		return false;
	memcpy(mimetype, url, charset-(url));
	mimetype[charset-(url)] = 0;

	if (!*mimetype)
		Q_strncpyz(mimetype, "text/plain", sizeof(mimetype));
	if (!*charsetval)
		Q_strncpyz(charsetval, "charset=US-ASCII", sizeof(charsetval));

	if (dl->notifystarted)
		dl->notifystarted(dl, *mimetype?mimetype:NULL);

	if (!dl->file)
	{
		if (*dl->localname)
		{
			FS_CreatePath(dl->localname, dl->fsroot);
			dl->file = FS_OpenVFS(dl->localname, "w+b", dl->fsroot);
		}
		else
			dl->file = FS_OpenTemp();
		if (!dl->file)
		{
			if (*dl->localname)
				Con_Printf("HTTP: Couldn't open file \"%s\"\n", dl->localname);
			else
				Con_Printf("HTTP: Couldn't open temporary file\n");
			dl->status = DL_FAILED;
			return false;
		}
	}

	data++;
	remaining = strlen(data);
	while(remaining > 0)
	{
		blocksize = Base64_Decode(block, sizeof(block), &data, &remaining);
		if (!blocksize)
		{
			dl->status = DL_FAILED;
			return false;
		}
		VFS_WRITE(dl->file, block, blocksize);
	}

	dl->status = DL_FINISHED;
	return false;
}
*/

qboolean DL_Decide(struct dl_download *dl)
{
	const char *url = dl->redir;
	if (!*url)
		url = dl->url;

	/*if (!strnicmp(url, "data:", 5))
		dl->poll = DataScheme_Decode;
	else*/
	if (!strnicmp(url, "http://", 7))
		dl->poll = HTTPDL_Poll;
	else if (!strnicmp(url, "https://", 8))
		dl->poll = HTTPDL_Poll;
	else
	{
		dl->status = DL_FAILED;
		return false;
	}
	return true;
}
#endif	/*!defined(FTE_TARGET_WEB)*/

static int http_reaping;		//FTESurf Patch 1114: inside HTTP_CL_Think, or a DL_Close callback
static qboolean http_fromwake;	//...and that HTTP_CL_Think is HTTP_Wake_Think's
#ifdef MULTITHREAD
static unsigned int dlthreads = 0;
#define MAXDOWNLOADTHREADS 4
#if defined(LOADERTHREAD)
static void HTTP_Wake_Think(void *ctx, void *data, size_t a, size_t b)
{
	//FTESurf Patch 1114: reaped from here as before -- a blocking COM_WorkerPartialSync on an
	//http image waits for exactly this -- but not inside HTTP code already running, and not a
	//threaded map download (reaponframe), whose callback renames and reloads: the frame's
	//HTTP_CL_Think reaps that one, not whichever main-queue drain this lands in.
	dlthreads--;
	if (!http_reaping)
	{
		http_fromwake = true;
		HTTP_CL_Think(NULL, NULL);
		http_fromwake = false;
	}
}
#endif
static int DL_Thread_Work(void *arg)
{
	struct dl_download *dl = arg;

	while (dl->threadenable)
	{
		if (!dl->poll(dl))
		{
			if (dl->status != DL_FAILED && dl->status != DL_FINISHED)
				dl->status = DL_FAILED;
			break;
		}
	}
	dl->threadenable = false;

#if defined(LOADERTHREAD) 
	COM_AddWork(WG_MAIN, HTTP_Wake_Think, NULL, NULL, 0, 0);
#endif
	return 0;
}

/*create a thread to perform the given download
to use: call DL_Create (not HTTP_CL_Get!) to get a context, then call this.
note that you need to call DL_Close from another thread, NOT IN THE NOTIFY FUNC.
the file handle must be safe to write to in threads.
*/
qboolean DL_CreateThread(struct dl_download *dl, vfsfile_t *file, void (*NotifyFunction)(struct dl_download *dl))
{
	if (!dl)
		return false;

	if (file)
		dl->file = file;
	if (NotifyFunction)
		dl->notifycomplete = NotifyFunction;

	dl->threadenable = true;
#if defined(LOADERTHREAD) 
	if (dlthreads < 4)
#endif
	{
		dl->threadctx = Sys_CreateThread("download", DL_Thread_Work, dl, THREADP_NORMAL, 0);
		if (!dl->threadctx)
			return false;
		dlthreads++;
	}

	return true;
}
#else
qboolean DL_CreateThread(struct dl_download *dl, vfsfile_t *file, void (*NotifyFunction)(struct dl_download *dl))
{
	if (!dl)
		return false;

	if (file)
		dl->file = file;
	if (NotifyFunction)
		dl->notifycomplete = NotifyFunction;

	return false;
}
#endif

/*FTESurf Patch 1114: a frame-polled download (HTTP_CL_Get) moved onto a download thread, its
  file opened HERE, on the calling thread: creating one adds to the fs hash unlocked
  (fs_win32.c:478), so the worker must only write to an open handle. FALSE: it stays polled,
  as it does when the download threads are all busy (a map should not queue behind them).*/
qboolean HTTP_CL_Thread(struct dl_download *dl)
{
#ifdef MULTITHREAD
#if defined(LOADERTHREAD)
	if (dlthreads >= MAXDOWNLOADTHREADS)
	{
		Con_DPrintf("http: %s on the main thread (download threads busy)\n", dl->url);
		return false;
	}
#endif
	if (!dl->file && *dl->localname)
	{
		FS_Remove(dl->localname, dl->fsroot);	//Windows' "w+b" keeps a stale .tmp's tail (fs_win32.c:457)
		FS_CreatePath(dl->localname, dl->fsroot);
		dl->file = FS_OpenVFS(dl->localname, "w+b", dl->fsroot);
	}
	dl->reaponframe = true;		//before the thread can finish
	if (dl->file && DL_CreateThread(dl, NULL, NULL))
	{
		Con_DPrintf("http: %s threaded\n", dl->url);
		return true;
	}
	dl->reaponframe = false;
	dl->threadenable = false;
#endif
	Con_DPrintf("http: %s on the main thread\n", dl->url);
	return false;
}

/*create a standalone download context*/
struct dl_download *DL_Create(const char *url)
{
	struct dl_download *newdl;
	newdl = malloc(sizeof(*newdl) + strlen(url)+1);
	if (!newdl)
		return NULL;
	memset(newdl, 0, sizeof(*newdl));
	newdl->url = (char*)(newdl+1);
	strcpy(newdl->url, url);
	newdl->poll = DL_Decide;
	newdl->fsroot = FS_GAMEONLY;
	newdl->sizelimit = 0x80000000u;	//some sanity limit.
#if !defined(SERVERONLY)
	newdl->qdownload.method = DL_HTTP;
#endif

#if !defined(FTE_TARGET_WEB)
	if (!newdl->poll(newdl))
	{
		free(newdl);
		newdl = NULL;
	}
#endif

	return newdl;
}

/*destroys an entire download context*/
void DL_Close(struct dl_download *dl)
{
	struct dl_download **link = NULL;

	for (link = &activedownloads; *link; link = &(*link)->next)
	{
		if (*link == dl)
		{
			*link = dl->next;
			break;
		}
	}

#if !defined(SERVERONLY)
	if (cls.download == &dl->qdownload)
		cls.download = NULL;
#endif
	if (dl->mainpolls > 1 || dl->reaponframe)	//FTESurf Patch 1114: the frame-polled ones, and the threaded maps
		Con_DPrintf("http: %s closed: %.1f ms on the main thread over %u frame polls, the longest %.1f ms\n",
		            dl->url, dl->mainpolltime * 1000, dl->mainpolls, dl->mainpollmax * 1000);

#ifdef MULTITHREAD
	dl->threadenable = false;
	if (dl->threadctx)
	{
		Sys_WaitOnThread(dl->threadctx);
		dl->threadctx = NULL;
	}
#endif
	if (dl->file && dl->file->seekstyle < SS_PIPE)
		VFS_SEEK(dl->file, 0);
	http_reaping++;		//FTESurf Patch 1114: its renames drain the main queue: no nested reap
	if (dl->notifycomplete)
		dl->notifycomplete(dl);
	http_reaping--;
	if (dl->abort)
		dl->abort(dl);
	if (dl->file)
		VFS_CLOSE(dl->file);
	if (dl->postdata)
		BZ_Free(dl->postdata);
	if (dl->authorization)
	{	//P2398
		memset(dl->authorization, 0, strlen(dl->authorization));
		Z_Free(dl->authorization);
		dl->authorization = NULL;
	}
	if (dl->postfile)	//FTESurf Patch 1746
		VFS_CLOSE(dl->postfile);
	dl->postfile = NULL;
	free(dl);
}

void DL_DeThread(void)
{
#ifdef MULTITHREAD
	//if we're about to fork, ensure that any downloads are properly parked so that there's no workers in an unknown state.
	struct dl_download *dl;
	for (dl = activedownloads; dl; dl = dl->next)
	{
		dl->threadenable = false;
		if (dl->threadctx)
		{
			Sys_WaitOnThread(dl->threadctx);
			dl->threadctx = NULL;
		}
	}
#endif
}

/*updates pending downloads*/
unsigned int HTTP_CL_GetActiveDownloads(void)
{
	struct dl_download *dl;
	unsigned int count = 0;

	for (dl = activedownloads; dl; dl = dl->next)
		count++;
	return count;
}

/*create a download context and add it to the list, for lazy people. not threaded*/
struct dl_download *HTTP_CL_Get(const char *url, const char *localfile, void (*NotifyFunction)(struct dl_download *dl))
{
	struct dl_download *newdl = DL_Create(url);
	if (!newdl)
		return newdl;

	newdl->notifycomplete = NotifyFunction;
	if (localfile)
		Q_strncpyz(newdl->localname, localfile, sizeof(newdl->localname));

	newdl->next = activedownloads;
	activedownloads = newdl;


#ifndef SERVERONLY
	if (!cls.download && localfile && !newdl->isquery)
	{
		cls.download = &newdl->qdownload;
		if (*newdl->localname)
			Q_strncpyz(newdl->qdownload.localname, newdl->localname, sizeof(newdl->qdownload.localname));
		else
			Q_strncpyz(newdl->qdownload.localname, newdl->url, sizeof(newdl->qdownload.localname));
		Q_strncpyz(newdl->qdownload.remotename, newdl->url, sizeof(newdl->qdownload.remotename));
		newdl->qdownload.starttime = Sys_DoubleTime();
	}
#endif

	return newdl;
}

struct dl_download *HTTP_CL_Put(const char *url, const char *mime, const char *data, size_t datalen, void (*NotifyFunction)(struct dl_download *dl))
{
	struct dl_download *dl;
	if (!*mime)
		return NULL;

	dl = HTTP_CL_Get(url, NULL, NotifyFunction);
	if (dl)
	{
		Q_strncpyz(dl->postmimetype, mime, sizeof(dl->postmimetype));
		dl->postdata = BZ_Malloc(datalen);
		memcpy(dl->postdata, data, datalen);
		dl->postlen = datalen;
	}
	return dl;
}

void HTTP_CL_Think(const char **curname, float *curpercent)
{
	struct dl_download *dl = activedownloads;
	struct dl_download **link = NULL;
#ifndef SERVERONLY
	float currenttime;
	size_t total;
	if (!activedownloads)
		return;
	currenttime = Sys_DoubleTime();
#endif

	http_reaping++;		//FTESurf Patch 1114: see HTTP_Wake_Think
	link = &activedownloads;
	while (*link)
	{
		dl = *link;
#ifdef MULTITHREAD
		if (dl->threadctx)
		{
			if ((dl->status == DL_FINISHED || dl->status == DL_FAILED) && !(http_fromwake && dl->reaponframe))
			{
				Sys_WaitOnThread(dl->threadctx);
				dl->threadctx = NULL;
				continue;
			}
		}
		else if (dl->threadenable)
		{
			if (dlthreads < MAXDOWNLOADTHREADS)
			{
				dl->threadctx = Sys_CreateThread("download", DL_Thread_Work, dl, THREADP_NORMAL, 0);
				if (dl->threadctx)
					dlthreads++;
				else
					dl->threadenable = false;
			}
		}
		else
#endif
		{
			//FTESurf Patch 983: one poll is one socket read (about 32 KB through TLS),
			//so a frame-polled download ran at a read per frame: 3.2 MB/s at 100 fps
			//against curl's ~10 MB/s from R2. Drain what has arrived, up to 2 ms.
			double started = Sys_DoubleTime();
			double until = started + 0.002;
			size_t before;
			qboolean alive;
			do
			{
				before = dl->completed;
				alive = dl->poll(dl);
			} while (alive && dl->status == DL_ACTIVE && dl->completed != before && Sys_DoubleTime() < until);
			started = Sys_DoubleTime() - started;	//FTESurf Patch 1114
			dl->mainpolltime += started;
			if (started > dl->mainpollmax)
				dl->mainpollmax = started;
			dl->mainpolls++;
			if (!alive)
			{
				*link = dl->next;
				DL_Close(dl);
				continue;
			}
		}
		link = &dl->next;

		if (curname && curpercent)
		{
			if (*dl->localname)
				*curname = (const char*)dl->localname;
			else
				*curname = (const char*)dl->url;

			if (dl->status == DL_FINISHED)
				*curpercent = 100;
			else if (dl->status != DL_ACTIVE)
				*curpercent = 0;
			else if (dl->totalsize <= 0)
				*curpercent = -1;
			else
				*curpercent = dl->completed*100.0f/dl->totalsize;
		}

#ifndef SERVERONLY
		if (!cls.download && !dl->isquery)
#ifdef MULTITHREAD
		if (!dl->threadenable || dl->threadctx)	//don't show pending downloads in preference to active ones.
#endif
		{
			cls.download = &dl->qdownload;
			dl->qdownload.method = DL_HTTP;
			if (*dl->localname)
				Q_strncpyz(dl->qdownload.localname, dl->localname, sizeof(dl->qdownload.localname));
			else
				Q_strncpyz(dl->qdownload.localname, dl->url, sizeof(dl->qdownload.localname));
			Q_strncpyz(dl->qdownload.remotename, dl->url, sizeof(dl->qdownload.remotename));
			dl->qdownload.starttime = Sys_DoubleTime();
		}

		if (dl->status == DL_FINISHED)
			dl->qdownload.percent = 100;
		else if (dl->status != DL_ACTIVE)
			dl->qdownload.percent = 0;
		else if ((total = dl->totalsize) <= 0)	//FTESurf Patch 1114: read once, a worker may reset it
		{
			dl->qdownload.sizeunknown = true;
			dl->qdownload.percent = 50;
		}
		else
			dl->qdownload.percent = dl->completed*100.0f/total;
		if (dl->completed != dl->qdownload.completedbytes || !dl->qdownload.progresstime)
			dl->qdownload.progresstime = Sys_DoubleTime();	//FTESurf Patch 1670: CL_MapDownloadHolds' stall test
		dl->qdownload.completedbytes = dl->completed;

		if (dl->qdownload.ratetime < currenttime)
		{
			dl->qdownload.ratetime = currenttime+1;
			dl->qdownload.rate = (dl->qdownload.completedbytes - dl->qdownload.ratebytes) / 1;
			dl->qdownload.ratebytes = dl->qdownload.completedbytes;
		}
#endif
	}
	http_reaping--;
}

void HTTP_CL_Terminate(void)
{
	struct dl_download *dl = activedownloads;
	struct dl_download *next = NULL;
	next = activedownloads;
	activedownloads = NULL;
	while (next)
	{
		dl = next;
		next = dl->next;
		DL_Close(dl);
	}
	HTTP_CL_Think(NULL, NULL);

#ifdef COOKIECOOKIECOOKIE
	Cookie_Monster();
#endif
}
#endif	/*WEBCLIENT*/


typedef struct 
{
	vfsfile_t funcs;

	char *data;
	size_t maxlen;
	size_t writepos;
	size_t readpos;
	void *mutex;
	int refs;
	qboolean terminate;	//one end has closed, make the other report failures now that its no longer needed.

	void *ctx;
	void (*callback) (void *ctx, vfsfile_t *pipe);
} vfspipe_t;

static qboolean QDECL VFSPIPE_Close(vfsfile_t *f)
{
	int r;
	vfspipe_t *p = (vfspipe_t*)f;
	Sys_LockMutex(p->mutex);
	r = --p->refs;
	p->terminate = true;
	Sys_UnlockMutex(p->mutex);
	if (!r)
	{
		free(p->data);
		Sys_DestroyMutex(p->mutex);
		free(p);
	}
	else if (p->callback)
		p->callback(p->ctx, f);
	return true;
}
static qofs_t QDECL VFSPIPE_GetLen(vfsfile_t *f)
{
	vfspipe_t *p = (vfspipe_t*)f;
	return p->writepos - p->readpos;
}
static qofs_t QDECL VFSPIPE_Tell(vfsfile_t *f)
{
	vfspipe_t *p = (vfspipe_t*)f;
	return p->readpos;
}
static qboolean QDECL VFSPIPE_Seek(vfsfile_t *f, qofs_t offset)
{
	vfspipe_t *p = (vfspipe_t*)f;
	p->readpos = offset;
	return true;
}
static int QDECL VFSPIPE_ReadBytes(vfsfile_t *f, void *buffer, int len)
{
	vfspipe_t *p = (vfspipe_t*)f;
	Sys_LockMutex(p->mutex);
	if (p->readpos > p->writepos)
		len = 0;
	if (len > p->writepos - p->readpos)
	{
		len = p->writepos - p->readpos;
		if (!len && p->terminate)
		{	//if we reached eof, we started with two refs and are down to 1 and we're reading, then its the writer side that disconnected.
			//eof is now fatal rather than 'try again later'.
			Sys_UnlockMutex(p->mutex);
			return -1;
		}
	}
	memcpy(buffer, p->data+p->readpos, len);
	p->readpos += len;
	Sys_UnlockMutex(p->mutex);
	return len;
}
static int QDECL VFSPIPE_WriteBytes(vfsfile_t *f, const void *buffer, int len)
{
	vfspipe_t *p = (vfspipe_t*)f;
	if (len < 0)
		return -1;
	Sys_LockMutex(p->mutex);
	if (p->terminate)
	{	//if we started with 2 refs, and we're down to one, and we're writing, then its the reader that closed. that means writing is redundant and we should signal an error.
		Sys_UnlockMutex(p->mutex);
		return -1;
	}
	if (p->readpos > 8192 && !p->funcs.Seek)
	{	//don't grow infinitely if we're reading+writing at the same time
		//if we're seekable, then we have to buffer the ENTIRE file.
		memmove(p->data, p->data+p->readpos, p->writepos-p->readpos);
		p->writepos -= p->readpos;
		p->readpos = 0;
	}
	if (p->writepos + len > p->maxlen)
	{
		p->maxlen = p->writepos + len;
		if (p->maxlen < (p->writepos-p->readpos)*2)	//over-allocate a little
			p->maxlen = (p->writepos-p->readpos)*2;
		if (p->maxlen > 0x8000000 && p->data)
		{
			p->maxlen = max(p->writepos,0x8000000);
			if (p->maxlen <= p->writepos)
			{
				Sys_UnlockMutex(p->mutex);
				return -1;	//try and get the caller to stop
			}
			len = min(len, p->maxlen - p->writepos);
		}
		p->data = realloc(p->data, p->maxlen);
	}
	memcpy(p->data+p->writepos, buffer, len);
	p->writepos += len;
	Sys_UnlockMutex(p->mutex);
	return len;
}

vfsfile_t *VFS_OpenPipeInternal(int refs, qboolean seekable, void (*callback)(void *ctx, vfsfile_t *file), void *ctx)
{
	vfspipe_t *newf;
	newf = malloc(sizeof(*newf));
	newf->refs = refs;
	newf->terminate = false;
	newf->mutex = Sys_CreateMutex();
	newf->data = NULL;
	newf->maxlen = 0;
	newf->readpos = 0;
	newf->writepos = 0;
	newf->funcs.Close = VFSPIPE_Close;
	newf->funcs.Flush = NULL;
	newf->funcs.GetLen = VFSPIPE_GetLen;
	newf->funcs.ReadBytes = VFSPIPE_ReadBytes;
	newf->funcs.WriteBytes = VFSPIPE_WriteBytes;

	newf->ctx = ctx;
	newf->callback = callback;

	if (seekable)
	{	//if this is set, then we allow changing the readpos at the expense of buffering the ENTIRE file. no more fifo.
		newf->funcs.Seek = VFSPIPE_Seek;
		newf->funcs.Tell = VFSPIPE_Tell;
		newf->funcs.seekstyle = SS_PIPE;
	}
	else
	{	//periodically reclaim read data to avoid memory wastage. this means that seeking can't work.
		newf->funcs.Seek = NULL;
		newf->funcs.Tell = NULL;
		newf->funcs.seekstyle = SS_UNSEEKABLE;
	}

	return &newf->funcs;
}
vfsfile_t *VFS_OpenPipeCallback(void (*callback)(void*ctx, vfsfile_t *file), void *ctx)
{
	return VFS_OpenPipeInternal(2, false, callback, ctx);
}

vfsfile_t *VFSPIPE_Open(int refs, qboolean seekable)
{
	return VFS_OpenPipeInternal(refs, seekable, NULL, NULL);
}

static int QDECL VFSPIPE_WriteBytes_Pair(vfsfile_t *f, const void *buffer, int len)
{
	f = ((vfspipe_t*)f)->ctx;	//swap to its partner
	if (!f)	//it got closed...
		return VFS_ERROR_EOF;
	return VFSPIPE_WriteBytes(f, buffer, len);	//read it directly.
}
static int QDECL VFSPIPE_ReadBytes_Pair(vfsfile_t *f, void *buffer, int len)
{
	f = ((vfspipe_t*)f)->ctx;	//swap to its partner
	if (!f)	//it got closed...
		return VFS_ERROR_EOF;
	return VFSPIPE_WriteBytes(f, buffer, len);	//read it directly.
}
static qboolean QDECL VFSPIPE_Close_Pair(vfsfile_t *f)
{
	vfspipe_t *p = ((vfspipe_t*)f)->ctx;
	if (p)
		p->ctx = NULL;	//don't allow writes to a dead pipe...
	return VFSPIPE_Close(f);
}
void VFSPIPE_OpenPair(vfsfile_t *pair[2])
{
	pair[0] = VFS_OpenPipeInternal(1, false, NULL, NULL);
	pair[1] = VFS_OpenPipeInternal(1, false, NULL, NULL);

	//cross-link them
	((vfspipe_t*)pair[0])->ctx = pair[1];
	((vfspipe_t*)pair[1])->ctx = pair[0];
	pair[0]->Close = VFSPIPE_Close_Pair;
	pair[1]->Close = VFSPIPE_Close_Pair;

	pair[0]->WriteBytes = VFSPIPE_WriteBytes_Pair;
	pair[1]->WriteBytes = VFSPIPE_WriteBytes_Pair;


	pair[0]->ReadBytes = VFSPIPE_ReadBytes_Pair;
	pair[1]->ReadBytes = VFSPIPE_ReadBytes_Pair;
}
