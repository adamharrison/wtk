#include <errno.h>
#include <lua.h>
#include <lualib.h>
#include <lauxlib.h>
#ifdef WTK_BUNDLED_LUA
	#include "lua.c"
#else
	#pragma message "Using system lua."
#endif
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <utime.h>
#include <errno.h>
#include <signal.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/time.h>

typedef struct { int fd; } generic_fd_t;

#define DIRSEP '/'

int f_stream_new(lua_State* L, int readfd, int writefd) {
		lua_newtable(L);
		if (readfd > 0) {
			lua_pushinteger(L, readfd);
			lua_rawseti(L, -2, 0);
		}
	  if (writefd > 0) {
			lua_pushinteger(L, writefd);
			lua_rawseti(L, -2, 1);
		}
		luaL_setmetatable(L, "wtk.c.stream");
		return 1;
}

static int f_stream_write(lua_State* L) {
		luaL_checktype(L, 1, LUA_TTABLE);
		size_t len;
		lua_rawgeti(L, 1, 1);
		if (lua_isnil(L, -1)) {
			lua_pushnil(L);
			lua_pushstring(L, "stream not open for writing");
			return 2;
		}
		int fd = luaL_checkinteger(L, -1);
		const char* chunk = luaL_checklstring(L, 2, &len);
		int blocking = lua_toboolean(L, 3);
		if (blocking)
			fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) & ~O_NONBLOCK);
		int written = write(fd, chunk, len);
		if (written == 0)
			return 0;
		if (written == -1 && (errno == EAGAIN || errno == EWOULDBLOCK))
			written = 0;
		if (blocking)
			fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
		if (written < 0) {
			lua_pushnil(L);
			lua_pushfstring(L, "error writing to stream: %s", strerror(errno));
			return 2;
		}
		lua_pushinteger(L, written);
		return 1;
}

static int f_stream_read(lua_State* L) {
		luaL_checktype(L, 1, LUA_TTABLE);
		int bytes = luaL_checkinteger(L, 2);
		int blocking = lua_toboolean(L, 3);
		lua_rawgeti(L, 1, 0);
		if (lua_isnil(L, -1)) {
			lua_pushnil(L);
			lua_pushstring(L, "stream not open for reading");
			return 2;
		}
		int fd = luaL_checkinteger(L, -1);
		lua_pop(L, 1);
		char buffer[16*1024]={0};
		luaL_Buffer b;
		luaL_buffinit(L, &b);
		int total_read = 0;
		if (blocking)
			fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) & ~O_NONBLOCK);
		while (total_read < bytes) {
			int to_read = sizeof(buffer) < (bytes - total_read) ? sizeof(buffer) : (bytes - total_read);
			int result = to_read > 0 ? read(fd, buffer, to_read) : 0;
			if (result == 0 && total_read == 0)
				return 0;
			if (result == -1 && (errno == EWOULDBLOCK || errno == EAGAIN))
				result = 0;
			if (result < 0) {
				if (blocking)
						fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
				return luaL_error(L, "error reading from stream: %s", strerror(errno));
			} else if (result > 0) {
				luaL_addlstring(&b, buffer, result);
				total_read += result;
			} else
				break;
		}
		if (blocking)
			fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
		luaL_pushresult(&b);
		return 1;
}

static int f_stream_seek(lua_State* L) {
	lua_rawgeti(L, 1, 0);
	int fd = lua_tointeger(L, -1);
	lua_pop(L, 1);
	if (fd == -1) {
		lua_rawgeti(L, 1, 1);
		fd = lua_tointeger(L, -1);
		lua_pop(L, 1);
	}
	const char* whence = luaL_checkstring(L, 2);
	int res = lseek(fd, luaL_checkinteger(L, 3), strcmp(whence, "cur") == 0 ? SEEK_CUR : (strcmp(whence, "end") == 0 ? SEEK_END : SEEK_SET));
	if (res == -1) {
		lua_pushnil(L);
		lua_pushstring(L, strerror(errno));
		return 2;
	}
	lua_pushinteger(L, res);
	return 1;
}

static int f_stream_close(lua_State* L) {
		luaL_checktype(L, 1, LUA_TTABLE);
		for (int i = 0; i < 2; ++i) {
			lua_rawgeti(L, 1, i);
			if (!lua_isnil(L, -1))
				close(luaL_checkinteger(L, -1));
			lua_pop(L, 1);
			lua_pushnil(L);
			lua_rawseti(L, 1, i);
		}
		return 0;
}

static const luaL_Reg stream_lib[] = {
		{ "__gc",      f_stream_close },
		{ "__read",    f_stream_read  },
		{ "__write",   f_stream_write },
		{ "seek",      f_stream_seek  },
		{ "close",     f_stream_close },
		{ NULL,        NULL           }
};


#ifndef _WIN32

	#include <sys/un.h>
	#include <sys/epoll.h>
	#include <sys/timerfd.h>

	static int f_loop_new(lua_State* L) {
		lua_newtable(L);
		int epollfd = epoll_create1(0);
		lua_pushinteger(L, epollfd); lua_setfield(L, -2, "epollfd");
		lua_newtable(L); lua_setfield(L, -2, "fds");
		lua_newtable(L); lua_setfield(L, -2, "deferred");
		int* running = lua_newuserdata(L, sizeof(int)); *running = 0; lua_setfield(L, -2, "running");
		luaL_setmetatable(L, "wtk.c.loop");
		return 1;
	}

	static int lua_tofd(lua_State* L, int index) {
		if (lua_type(L, index) == LUA_TNUMBER) {
			return lua_tointeger(L, index);
		} else {
			luaL_checktype(L, index, LUA_TUSERDATA);
			generic_fd_t* fd = lua_touserdata(L, index);
			return fd->fd;
		}
	}

	static int f_loop_add(lua_State* L) {
		if (lua_type(L, 2) == LUA_TFUNCTION) {
			luaL_getsubtable(L, 1, "deferred");
			int length = lua_rawlen(L, -1);
			luaL_checktype(L, 2, LUA_TFUNCTION);
			lua_pushvalue(L, 2);
			lua_rawseti(L, -2, length + 1);
			lua_pushvalue(L, 1);
			return 1;
		}
		int mask = EPOLLRDHUP | EPOLLPRI | EPOLLERR | EPOLLHUP;
		if (lua_type(L, 4) == LUA_TSTRING)	{
			const char* type = lua_tostring(L, 4);
			if (strcmp(type, "read") == 0 || strcmp(type, "both") == 0)
				mask |= EPOLLIN;
			if (strcmp(type, "write") == 0 || strcmp(type, "both") == 0)
				mask |= EPOLLOUT;
		} else
			mask |= EPOLLIN;
		if (lua_isboolean(L, 5))
			mask |= EPOLLET;
		lua_getfield(L, 1, "epollfd");
		int epollfd = luaL_checkinteger(L, -1);
		lua_pop(L, 1);
		int is_table = lua_type(L, 2) == LUA_TTABLE;
		int length = is_table ? lua_rawlen(L, 2) : 1;

		lua_newtable(L);
		luaL_checktype(L, 3, LUA_TFUNCTION);
		lua_pushvalue(L, 3); // push callback
		lua_rawseti(L, -2, 1);
		lua_pushvalue(L, 2); // push object
		lua_rawseti(L, -2, 2);
		int table = lua_gettop(L);

		for (int i = 0; i < length; ++i) {
			int fd;
			if (is_table) {
				lua_rawgeti(L, 2, i + 1);
				fd = lua_tofd(L, -1);
				lua_pop(L, 1);
			} else {
				fd = lua_tofd(L, 2);
			}
			struct epoll_event event = { .events = mask, .data = { .fd = fd } };
			if (epoll_ctl(epollfd, EPOLL_CTL_ADD, fd, &event))
				return luaL_error(L, "unable to add fd %d: %s", fd, strerror(errno));
			luaL_getsubtable(L, 1, "fds");
			lua_pushinteger(L, fd); 
			lua_pushvalue(L, table);
			lua_rawset(L, -3);
			lua_pushinteger(L, fd); // Should probably fix this up to actually handle muliptle FDs correctly.
		}
		return 1;
	}

	static int f_loop_rm(lua_State* L) {
		int fd = lua_tofd(L, 2);
		lua_getfield(L, 1, "epollfd");
		epoll_ctl(luaL_checkinteger(L, -1), EPOLL_CTL_DEL, fd, NULL);
		luaL_getsubtable(L, 1, "fds");
		lua_pushinteger(L, fd);
		lua_pushnil(L); 
		lua_rawset(L, -3);
		lua_pop(L, 1);
		return 1;
	}

	static int f_loop_run(lua_State* L) {
		lua_getfield(L, 1, "running");
		int* running = lua_touserdata(L, -1);
		*running = 1;
		lua_getfield(L, 1, "epollfd");
		int epollfd = luaL_checkinteger(L, -1);
		struct epoll_event ev = {0}, events[100] = {0};
		luaL_getsubtable(L, 1, "fds");
		while (*running) {
			luaL_getsubtable(L, 1, "deferred");
			lua_newtable(L);
			lua_setfield(L, 1, "deferred");
			size_t len = lua_rawlen(L, -1);
			if (len) {
				for (int i = 1; i <= len; ++i) {
					lua_rawgeti(L, -1, i);
					lua_call(L, 0, 0);
				}
			}
			lua_pop(L, 1);
			int nfds = epoll_wait(epollfd, events, 100, len > 0 ? 0 : -1);
			for (int n = 0; n < nfds; ++n) {
				lua_pushinteger(L, events[n].data.fd);
				lua_rawget(L, -2);
				if (!lua_isnil(L, -1)) { // in the case where we've removed the callback, and there are lingering events.
					lua_rawgeti(L, -1, 1);
					if (lua_pcall(L, 0, 1, 0))
						return luaL_error(L, "error running callback: %s", lua_tostring(L, -1));
					lua_pop(L, 2);
				} else {
					// epoll_ctl(epollfd, EPOLL_CTL_DEL, events[n].data.fd, NULL);
					lua_pop(L, 1);
				}
			}
		}
		return 1;
	}

	static int f_loop_stop(lua_State* L) {
		lua_getfield(L, 1, "running");
		*((int*)lua_touserdata(L, -1)) = 0;
		lua_pop(L, 1);
		return 1;
	}

	static int f_loop_gc(lua_State* L) {
		lua_getfield(L, 1, "epollfd");
		close(luaL_checkinteger(L, -1));
		return 1;
	}

	static const luaL_Reg loop_lib[] = {
		{ "new",      f_loop_new   },
		{ "add",      f_loop_add   },
		{ "rm",       f_loop_rm    },
		{ "run",      f_loop_run   },
		{ "stop",		 f_loop_stop  },
		{ "__gc",     f_loop_gc    },
		{ NULL,       NULL }
	};
	
	static int f_countdown_new(lua_State* L) {
		double offset = luaL_checknumber(L, 1);
		int fd = timerfd_create(CLOCK_MONOTONIC, 0);
		struct itimerspec new_value = {0};
		new_value.it_value.tv_sec = (int)offset;
		new_value.it_value.tv_nsec = (int)(fmod(offset, 1.0) * (1000000000.0));
		new_value.it_interval.tv_sec = 0;
		new_value.it_interval.tv_nsec = 0;
		if (timerfd_settime(fd, 0, &new_value, NULL) == -1) {
			lua_pushnil(L);
			lua_pushfstring(L, "can't set timer: %s", strerror(errno));
			return 2;
		}
		return f_stream_new(L, fd, -1);
	}

	static int f_pipe_new(lua_State* L) {
		int fds[2];
		if (pipe(fds) == -1) {
			lua_pushnil(L);
			lua_pushfstring(L, "unable to create pipe: %s", strerror(errno));
			return 2;
		}
		fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL, 0) | O_NONBLOCK);
		fcntl(fds[1], F_SETFL, fcntl(fds[0], F_GETFL, 0) | O_NONBLOCK);
		return f_stream_new(L, fds[0], fds[1]);
	}
	

	static int f_file_new(lua_State* L) {
		const char* flags = luaL_optstring(L, 2, "rb");
		int flagInt = 0;
		if (strchr(flags, 'r') && (strchr(flags, 'w') || strchr(flags, 'a')))
			flagInt = O_RDWR;
		else if (strchr(flags, 'r'))
			flagInt = O_RDONLY;
		else if (strchr(flags, 'w') || strchr(flags, 'a'))
			flagInt = O_WRONLY;
		if (strchr(flags, 'w'))
			flagInt |= O_TRUNC | O_CREAT;
		if (strchr(flags, 'a'))
			flagInt |= O_APPEND | O_CREAT;
		int fd = open(luaL_checkstring(L, 1), flagInt | O_NONBLOCK, S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH);
		if (fd == -1) {
			lua_pushnil(L);
			lua_pushfstring(L, "unable to open file %s: %s", luaL_checkstring(L, 1), strerror(errno));
			return 2;
		}
		return f_stream_new(L, strchr(flags, 'r') ? fd : -1, (strchr(flags, 'w') || strchr(flags, 'a')) ? fd : -1);
	}
	
#endif

static int f_system_ls(lua_State* L) {
	DIR* dir = opendir(luaL_checkstring(L, 1));
	if (!dir) {
		lua_pushnil(L);
		lua_pushstring(L, strerror(errno));
		return 2;
	}
	struct dirent* entry;
	int i = 1;
	lua_newtable(L);
	while ((entry = readdir(dir)) != NULL) {
		if (strcmp(entry->d_name, "..") == 0 || strcmp(entry->d_name, ".") == 0 )
			continue;
		lua_newtable(L);
		lua_pushstring(L, entry->d_name);
		lua_setfield(L, -2, "name");
		if (entry->d_type != DT_UNKNOWN) {
			lua_pushstring(L, entry->d_type == DT_DIR ? "dir" : (entry->d_type == DT_REG ? "file" : "other"));
			lua_setfield(L, -2, "type");
		}
		lua_rawseti(L, -2, i++);
	}
	closedir(dir);
	return 1;
}

static int f_system_mkdir(lua_State* L) {
	for (int i = 1; i <= lua_gettop(L); ++i) {
		if (mkdir(luaL_checkstring(L, i), S_IRWXU | S_IRWXG | S_IROTH | S_IXOTH)) {
			lua_pushnil(L);
			lua_pushstring(L, strerror(errno));
			return 2;
		}
	}
	lua_pushboolean(L, 1);
	return 1;
}

static int f_system_rmdir(lua_State* L) {
	if (rmdir(luaL_checkstring(L, 1))) {
		lua_pushnil(L);
		lua_pushstring(L, strerror(errno));
		return 2;
	}
	lua_pushboolean(L, 1);
	return 1;
}

static int f_system_symlink(lua_State* L) {
	if (symlink(luaL_checkstring(L, 1), luaL_checkstring(L, 2))) {
		lua_pushnil(L);
		lua_pushstring(L, strerror(errno));
		return 2;
	}
	lua_pushboolean(L, 1);
	return 1;
}


static int f_system_realpath(lua_State* L) {
	char path[PATH_MAX];
	if (!realpath(luaL_checkstring(L, 1), path)) {
		lua_pushnil(L);
		lua_pushstring(L, strerror(errno));
		return 2;
	}
	lua_pushstring(L, path);
	return 1;
}

static int f_system_stat(lua_State* L) {
	struct stat file;
	if (lstat(luaL_checkstring(L, 1), &file)) {
		lua_pushnil(L);
		lua_pushstring(L, strerror(errno));
		return 2;
	}
	lua_newtable(L);
	if (S_ISLNK(file.st_mode)) {
		char path[PATH_MAX] = {0};
		if (stat(luaL_checkstring(L, 1), &file) || !realpath(luaL_checkstring(L, 1), path)) {
			lua_pushnil(L);
			lua_pushstring(L, strerror(errno));
			return 2;
		}
		lua_pushliteral(L, "symlink");
		lua_pushstring(L, path);
		lua_rawset(L, -3);
	}
	lua_pushnumber(L, file.st_mtime), lua_setfield(L, -2, "mtime");
	lua_pushinteger(L, file.st_size), lua_setfield(L, -2, "size");
	lua_pushstring(L, S_ISREG(file.st_mode) ? "file" : (S_ISDIR(file.st_mode) ? "dir" : (S_ISSOCK(file.st_mode) ? "socket" : "other"))), lua_setfield(L, -2, "type");
	return 1;
}

static int f_system_utime(lua_State* L) {
	const char* path = luaL_checkstring(L, 1);
	struct timeval file_times[] = { { time(NULL), 0 }, { time(NULL), 0 } };
	if (lua_type(L, 2) == LUA_TTABLE) {
		const char* labels[] = { "atime", "mtime" };
		for (int i = 0; i < 2; i++) {
			lua_getfield(L, 2, labels[i]);
			if (!lua_isnil(L, -1)) {
				file_times[i].tv_sec = floor(lua_tonumber(L, -1));
				file_times[i].tv_usec = (lua_tonumber(L, -1) - file_times[i].tv_sec);
			}
			lua_pop(L, 1);
		}
	}
	if (utimes(path, file_times)) {
		lua_pushnil(L);
		lua_pushstring(L, strerror(errno));
		return 2;
	}
	lua_pushboolean(L, 1);
	return 1;
}

static int f_system_time(lua_State* L) {
	struct timeval tv;
	gettimeofday(&tv, NULL);
	lua_pushnumber(L, (double)tv.tv_sec + tv.tv_usec / 1000000.0);
	return 1;
}

static int f_system_isatty(lua_State* L){
	lua_pushboolean(L, isatty(luaL_checkinteger(L, 1)));
	return 1;
}

static int f_system_sleep(lua_State* L) {
	usleep(luaL_checknumber(L, 1) * 1000000);
	return 0;
}

static int f_system_thread(lua_State* L) {
	lua_pushthread(L);
	return 1;
}

static const luaL_Reg io_lib[] = {
	{ "pipe",      f_pipe_new       },
	{ "file",      f_file_new       },
	{ "countdown", f_countdown_new  },
};

static const luaL_Reg system_lib[] = {
	{ "ls",        f_system_ls      },
	{ "mkdir",     f_system_mkdir   },
	{ "rmdir",     f_system_rmdir   },
	{ "symlink",   f_system_symlink },
	{ "stat",      f_system_stat    },
	{ "utime",     f_system_utime   },
	{ "realpath",  f_system_realpath},
	{ "time",      f_system_time    },
	{ "sleep",     f_system_sleep   },
	{ "isatty",	  f_system_isatty  },
	{ "thread", 	 f_system_thread  },
	{ NULL,        NULL }
};

int luaW_loadblock(lua_State* L, const char* name, int line, const char* str) {
	char namebuffer[PATH_MAX];
	snprintf(namebuffer, sizeof(namebuffer), "=%s", strrchr(name, DIRSEP) ? strrchr(name, DIRSEP) + 1 : name);
	size_t len = strlen(str);
	char* strbuffer = malloc(line + len);
	for (int i = 0; i < line - 1; ++i)
		strbuffer[i] = '\n';
	memcpy(&strbuffer[line - 1], str, len);
	int res = luaL_loadbuffer(L, strbuffer, line + len - 1, namebuffer);
	free(strbuffer);
	return res;
}


#define luaW_newclass(L, name) lua_pushliteral(L, #name), luaL_newmetatable(L, "wtk.c." #name), luaL_setfuncs(L, name##_lib, 0), lua_pushvalue(L, -1), lua_setfield(L, -2, "__index"), lua_rawset(L, -3)

int luaopen_wtk_c(lua_State* L) {
	lua_newtable(L);
	luaW_newclass(L, system);
	lua_getfield(L, -1, "system");
	lua_pushliteral(L, "arch");
	#if defined(__x86_64__) || defined(_M_X64)
		lua_pushliteral(L, "x86_64");
	#elif defined(i386) || defined(__i386__) || defined(__i386) || defined(_M_IX86)
		lua_pushliteral(L, "x86");
	#elif defined(__aarch64__) || defined(_M_ARM64)
		lua_pushliteral(L, "aarch64");
	#endif 
	lua_rawset(L, -3);
	lua_pushliteral(L, "platform");
	#ifdef _WIN32
		lua_pushliteral(L, "windows");
	#else 
		lua_pushliteral(L, "linux");
	#endif
	lua_rawset(L, -3);
	lua_pop(L, 1);
	#ifndef _WIN32
		luaW_newclass(L, stream);
		luaW_newclass(L, loop);
	#endif
	luaW_newclass(L, io);
	lua_getfield(L, -1, "io");
	f_stream_new(L, 0, -1), lua_setfield(L, -2, "stdin");
	f_stream_new(L, -1, 1), lua_setfield(L, -2, "stdout");
	f_stream_new(L, -1, 2), lua_setfield(L, -2, "stderr");
	lua_pop(L, 1);
	if (luaW_loadblock(L, __FILE__, __LINE__, "local wtk = ...\n\
	function merge(...) local r = {} for _, t in ipairs({ ... }) do for k, v in pairs(t) do r[k] = v end end return r end\n\
	function map(func, t) local r = {} for i, v in ipairs(t) do table.insert(r, func(v,i)) end return r end\n\
	function filter(func, t) local r = {} for i, v in ipairs(t) do if func(v,i) then table.insert(r, v) end end return r end\n\
	function keys(t) local r = {} for k,v in pairs(t) do table.insert(r, k) end return r end\n\
	function values(t) local r = {} for k,v in pairs(t) do table.insert(r, v) end return r end\n\
	wtk.Loop = wtk.loop\n\
	wtk.Stream = wtk.stream\n\
	wtk.Stream.__index = wtk.Stream\n\
	function wtk.Loop:job_step(job)\n\
		job.last_activity = wtk.system.time()\n\
		if coroutine.status(job.co) ~= 'dead' then\n\
			local results = { select(2, assert(coroutine.resume(job.co, job))) }\n\
			if coroutine.status(job.co) ~= 'dead' then\n\
				local index = 1\n\
				for _, result in ipairs(results) do\n\
					if result and (type(result) ~= 'number' or result > 0) then\n\
						if type(result) == 'number' then \n\
							result = { time = wtk.io.countdown(result) } \n\
							result.fd = result.time[0]\n\
						elseif result.socket then\n\
							result.fd = result.socket\n\
						end\n\
						if not result.type then result.type = 'read' end\n\
						if not job.waiting[index] or job.waiting[index].fd ~= result.fd or job.waiting[index].type ~= result.type then\n\
							if job.waiting[index] then self:rm(job.waiting[index].fd) end\n\
							job.waiting[index] = result\n\
							self:add(result.fd, function() if result.time then self:rm(result.fd) end self:job_step(job) end, result.type, result.edge)\n\
						end\n\
						index = index + 1\n\
					end\n\
				end\n\
				for i = #job.waiting, index, -1 do\n\
					self:rm(job.waiting[i].fd)\n\
					job.waiting[i] = nil\n\
				end\n\
				if index == 1 then\n\
					self:add(function() self:job_step(job) end)\n\
				end\n\
			end\n\
		end\n\
		if coroutine.status(job.co) == 'dead' and #job.waiting > 0 then \n\
			for i,v in ipairs(job.waiting) do self:rm(v.fd) end\n\
			job.waiting = {}\n\
		end\n\
		return job\n\
	end\n\
	function wtk.Stream:write(chunk)\n\
			local yieldable = coroutine.isyieldable()\n\
			chunk = tostring(chunk)\n\
			while #chunk > 0 do\n\
					local total_written = self:__write(chunk, not yieldable)\n\
					if not total_written then\n\
						break\n\
					elseif total_written > 0 then\n\
							chunk = chunk:sub(total_written + 1)\n\
					elseif yieldable then\n\
							self:yield()\n\
					end\n\
			end\n\
			return self\n\
	end\n\
	function wtk.Stream:lines() return function() return self:read('*line') end end\n\
	function wtk.Stream:flush() return self end\n\
	function wtk.Stream:print(chunk, ...) return self:write(string.format(chunk .. '\\n', ...)) end\n\
	function wtk.Stream:yield(...) coroutine.yield({ fd = self[0] or self[1], type = self[0] and self[1] and 'both' or (self[0] and 'read' or 'write') }, ...) end\n\
	function wtk.Stream:read(target, nonblocking)\n\
			if not self.buffer then self.buffer = '' end\n\
			local yieldable = coroutine.isyieldable()\n\
			if type(target) == 'number' then \n\
					if target > #self.buffer then \n\
						while true do\n\
							local chunk = self:__read(target - #self.buffer, not yieldable)\n\
							if not chunk then \n\
								if #self.buffer > 0 then\n\
									break \n\
								else\n\
									return nil\n\
								end\n\
							end\n\
							if #chunk > 0 then\n\
								self.buffer = self.buffer .. chunk\n\
								break\n\
							elseif nonblocking then\n\
								break\n\
							elseif yieldable then\n\
								coroutine.yield({ fd = self[0] })\n\
							end\n\
						end\n\
					end\n\
					local bytes = self.buffer\n\
					self.buffer = bytes:sub(target + 1)\n\
					return bytes:sub(1, target)\n\
			else\n\
					assert(type(target) == 'string', 'unknown read target')\n\
					if target:find('^%*?[aA]') then \n\
							target = 'a'\n\
					elseif target:find('^%*?[lL]') then\n\
							target = 'l'\n\
					else\n\
							error('unknown read target', 1)\n\
					end\n\
					local chunks = { }\n\
					while true do\n\
							local chunk\n\
							if #chunks == 0 and self.buffer and #self.buffer > 0 then\n\
									chunk = self.buffer\n\
							else\n\
									chunk = self:__read(16*1024, not yieldable)\n\
							end\n\
							if not chunk then\n\
								if #chunks > 0 then\n\
									break \n\
								else\n\
									return nil\n\
								end\n\
							end\n\
							if #chunk > 0 then\n\
									local s,e\n\
									if target == 'l' then\n\
											s,e = chunk:find('[\\r\\n]')\n\
											if chunk:byte(s) == 13 and chunk:byte(s+1) == 10 then e = e + 1 end\n\
									end\n\
									if s then\n\
											table.insert(chunks, chunk:sub(1, s - 1))\n\
											self.buffer = chunk:sub(e + 1)\n\
											break\n\
									else\n\
											table.insert(chunks, chunk)\n\
									end\n\
							elseif yieldable then\n\
								coroutine.yield({ fd = self[0] })\n\
							end\n\
					end\n\
					return table.concat(chunks)\n\
			end\n\
	end\n\
	function wtk.Loop:signal(signal, func) if not self.signals then self.signals = {} self:add(SIGNALFD[0], function() self.signals[SIGNALFD:read(1):byte(1)]() end) end SIGNAL(signal) self.signals[signal] = func end\n\
	function wtk.Loop:job(func) return self:job_step(wtk.Promise.new({ kill = function(job) assert(coroutine.close(job.co)) self:job_step(job) job:reject('killed') end, running = function(j) return coroutine.status(j.co) ~= 'dead' end, waiting = {}, co = coroutine.create(function(job) try(function() job:resolve(func(job)) end, function(err) job:reject(err) end, function() for i,v in ipairs(job.waiting) do self:rm(v.fd) end job.waiting = {} end) end) })) end\n\
	function wtk.Loop:await(t)\n\
		if type(t) ~= 'table' or #t == 0 then t = { t } end\n\
		local signal = wtk.io.pipe()\n\
		local status, result\n\
		local prom = wtk.Promise.all(t):done(function(t) status, result = true, t end):fail(function(t) status, result = false, t end):always(function() signal:write('1') end)\n\
		if status == nil then coroutine.yield({ fd = signal[0] }) end\n\
		if not status then error(result) end\n\
		return result\n\
	end\n\
	wtk.Promise = {}\n\
	setmetatable({}, wtk.Promise)\n\
	wtk.Promise.__index = wtk.Promise\n\
	function wtk.Promise.new(hash) local self = setmetatable({ resolved = nil, rejected = nil, doneh = {}, failh = {} }, wtk.Promise) for k,v in pairs(hash or {}) do self[k] = v end return self end\n\
	function wtk.Promise:on(done, fail) if self.resolved and done then done(table.unpack(self.resolved)) end if self.rejected and fail then fail(table.unpack(self.rejected)) end table.insert(self.doneh, done) table.insert(self.failh, fail) return self end\n\
	function wtk.Promise:done(func) return self:on(func) end\n\
	function wtk.Promise:fail(func) return self:on(nil, func) end\n\
	function wtk.Promise:always(func) return self:on(func, func) end\n\
	function wtk.Promise:resolve(...) self.resolved = { ... } for k,v in ipairs(self.doneh) do v(table.unpack(self.resolved)) end return self end\n\
	function wtk.Promise:reject(...) self.rejected = { ... } for k,v in ipairs(self.failh) do v(table.unpack(self.rejected)) end return self end\n\
	function wtk.Promise.all(promises, func)\n\
		local res, fail, total = {}, false, 0\n\
		local prom = wtk.Promise.new()\n\
		for i, promise in ipairs(promises) do\n\
			promise:done(function(r) \n\
				total = total + 1\n\
				res[i] = r \n\
				if total == #promises then \n\
					prom:resolve(res) \n\
				end\n\
			end):fail(function(r) prom:reject(r) end)\n\
		end\n\
		return prom\n\
	end\n\
	wtk.error = {\n\
		__tostring = function(self) return tostring(self.error or self.stack) end,\n\
		new = function(err, level)\n\
			if type(err) == 'table' and getmetatable(err) == wtk.error then return err end\n\
			return setmetatable({ error = err, stack = debug.traceback(nil, level or 2) }, wtk.error)\n\
		end\n\
	}\n\
	wtk.try = function(func, catch, always, ...)\n\
		local caught_error, catch_error, always_error, status\n\
		local results = { xpcall(func, function(err)\n\
			caught_error = err\n\
			if type(caught_error) ~= 'table' or getmetatable(caught_error) ~= wtk.error then\n\
				caught_error = wtk.error.new(err, 3)\n\
			end\n\
			if catch then\n\
				xpcall(catch, function(err) \n\
					catch_error = wtk.error.new(err, 3)\n\
				end, caught_error)\n\
			else\n\
				catch_error = caught_error\n\
			end\n\
		end, ...) }\n\
		if always then\n\
			xpcall(always, function(err)\n\
				always_error = wtk.error.new(err, 3)\n\
			end, caught_error)\n\
		end\n\
		if always_error or catch_error then\n\
			error(always_error or catch_error, 0)\n\
		end\n\
		return table.unpack(results)\n\
	end\n\
	try = wtk.try\n\
	package.loaded['wtk'] = wtk\n\
	package.loaded['wtk.c.loop'] = wtk.loop\n\
	package.loaded['wtk.c.system'] = wtk.system\n\
	wtk.system.mtime = function(path) local s, err = wtk.system.stat(path) if not s then return nil, err end return s.mtime end\n\
	wtk.system.rmrf = function(...) local s, err for _, path in ipairs({ ... }) do s, err = wtk.system.stat(path) if s and s.type == 'dir' then for _, e in ipairs(wtk.system.ls(path)) do s, err = wtk.system.rmrf(path .. '/' .. e.name) if not s then break end end if s then s, err = wtk.system.rmdir(path) end elseif s then s, err = os.remove(path) end if not s then break end end return s, err end\n\
	function wtk.pargs(arguments, options, short_options)\n\
		local args = {}\n\
		local i = 1\n\
		for k,v in pairs(arguments) do if math.type(k) ~= 'integer' then args[k] = v end end\n\
		while i <= #arguments do\n\
			local s,e, option, value = arguments[i]:find('^%-%-([^=]+)=?(.*)')\n\
			local option_name = s and (options[option] and option or option:gsub('^no%-', ''))\n\
			if not s and short_options then\n\
				s,e, option = arguments[i]:find('^%-(%w)')\n\
				if s and short_options[option] and options[short_options[option]] then\n\
					option_name = short_options[option]\n\
					option = option_name\n\
				end\n\
			end\n\
			if options[option_name] then\n\
				local flag_type = options[option_name]\n\
				if flag_type == 'flag' then\n\
					args[option_name] = (option_name == option or not option:find('^no-')) and true or false\n\
				elseif flag_type == 'string' or flag_type == 'number' or flag_type == 'array' then\n\
					if not value or value == '' then\n\
						if i == #arguments then error('option ' .. option .. ' requires a ' .. flag_type) end\n\
						value = arguments[i+1]\n\
						i = i + 1\n\
					end\n\
					if flag_type == 'number' then\n\
						value = assert(tonumber(value), 'option ' .. option .. ' should be a number')\n\
					end\n\
					if flag_type == 'array' then\n\
						args[option] = args[option] or {}\n\
						table.insert(args[option], value)\n\
					else\n\
						args[option] = value\n\
					end\n\
				else\n\
					error('unknown flag type ' .. flag_type .. ' for ' .. option_name)\n\
				end\n\
			else\n\
				local flags = nil\n\
				s,e,flags = arguments[i]:find('^%-(%w+)')\n\
				if short_options and flags then\n\
					for i = 1, #flags do\n\
						local op = short_options[flags:sub(i, i)]\n\
						if op then\n\
							assert(options[op] == 'flag', 'requries ' .. op .. ' to be a flag')\n\
							args[op] = true\n\
						end\n\
					end\n\
				end\n\
				if not flags then\n\
					table.insert(args, arguments[i])\n\
				end\n\
			end\n\
			i = i + 1\n\
		end\n\
		return args\n\
	end"))
		return lua_error(L);
	lua_pushvalue(L, -2);
	lua_call(L, 1, 0);
	return 1;
}

#ifdef WTK_MAKE_PACKER
	// used to pack files into a single C file
	// usage: [ ! -f packer ] && $CC ../../src/wtk.c -DMAKE_PACKER -o packer -lm && ./packer *.lua > packed.c
	int main(int argc, char* argv[]) {
		lua_State* L = luaL_newstate();
		luaL_openlibs(L);
		if (luaW_loadblock(L, __FILE__, __LINE__, "\n\
			print('#define WTK_PACKED\\nconst char* luaW_packed[] = {') \n\
			for i,file in ipairs({ ... }) do \n\
				local package, cont = file:gsub('/', '.'):gsub('.*wtk', 'wtk'):gsub('%.lua$', '')\n\
				local type = file:find('%.lua$') and 'lua' or 'file'\n\
				io.stderr:write('Packing ' .. file .. ' (' .. package .. ')...\\n')\n\
				cont = assert(io.open(file, 'rb'), 'Cannot find file ' .. file):read('*all')\n\
				if type == 'lua' then cont = string.dump(assert(load(cont, '='..package))) end\n\
				cont = cont:gsub('.',function(c) return string.format('\\\\x%02X',string.byte(c)) end) \n\
				print('\t\\\"'..file:gsub('/', '.'):gsub('.*wtk', 'wtk'):gsub('%.lua$', '') ..'\\\",\\\"'..type..'\\\",\\\"'..cont..'\\\",(void*)'..math.floor(#cont/4)..',')\n\
			end\n\
			print(\"(void*)0, (void*)0, (void*)0\\n};\")")
		) {
			fprintf(stderr, "error loading packer: %s\n", lua_tostring(L, -1));
			return -1;
		}
		for (int i = 1; i < argc; ++i)
			lua_pushstring(L, argv[i]);
		if (lua_pcall(L, argc - 1, 0, 0)) {
			fprintf(stderr, "error running packer: %s\n", lua_tostring(L, -1));
			return -1;
		}
		return 0;
	}
	int luaW_packlua(lua_State* L, const char* directory) { return 0; }
	#define main main_
#else
	#include <packed.lua.c>
	int luaW_packlua(lua_State* L, const char* directory) {
		#ifndef WTK_UNPACKED
			lua_newtable(L);
			lua_pushvalue(L, -1);
			lua_setglobal(L, "packed");
			lua_getfield(L, LUA_REGISTRYINDEX, LUA_PRELOAD_TABLE);
			for (int i = 0; luaW_packed[i]; i += 4) {
				lua_pushstring(L, (strncmp(luaW_packed[i], directory, strlen(directory)) == 0) ? &luaW_packed[i][strlen(directory)+1] : luaW_packed[i]);
				if (strcmp(luaW_packed[i+1], "lua") == 0)  {
					char path[1024] = {0};
					snprintf(path, sizeof(path), "%s.lua", luaW_packed[i]);
					if (luaL_loadbuffer(L, luaW_packed[i+2], (size_t)luaW_packed[i+3], path)) {
						lua_pushfstring(L, "error loading %s: %s", luaW_packed[i], lua_tostring(L, -1));
						return -1;
					}
					lua_rawset(L, -3);
				} else {
					lua_pushlstring(L, luaW_packed[i+2], (size_t)luaW_packed[i+3]);
					lua_rawset(L, -4);
				}
			}
			lua_pop(L, 2);
		#else
			#pragma message "Using unpacked lua modules."
			lua_getglobal(L, "package");
			lua_pushstring(L, "./?.lua;./?/init.lua;");
			if (directory && strcmp("directory", ".") != 0)
				lua_pushfstring(L, "%s/?.lua;%s/?/init.lua;", directory, directory);
			lua_getfield(L, directory && strcmp("directory", ".") != 0 ? -3 : -2, "path");
			lua_concat(L, directory && strcmp("directory", ".") != 0 ? 3 : 2);
			lua_setfield(L, -2, "path");
			lua_pop(L, 1);
		#endif
		return 0;
	}
#endif


#define luaW_loadentry(L, init) luaW_loadblock(L, "luaW_loadentry", 1, "(package.preload." init " or assert(loadfile(assert(package.searchpath(\"" init "\", package.path)))))(...)")

int luaW_run(lua_State* L, int argc, char* argv[]) {
	if (argc > 0) {
		lua_pushstring(L, argv[0]);	
		lua_setglobal(L, "ARGV0");
		for (int i = 1; i < argc; ++i) 
			lua_pushstring(L, argv[i]);
	}
	return lua_pcall(L, argc - 1, LUA_MULTRET, 0);
}

#define MAX_LUAWLS 1024
static lua_State* luaWLs[MAX_LUAWLS] = {0};
static int luaWLsPipes[MAX_LUAWLS] = {0};

static void luaW_exitsignal(int sig) {
	for (int i = 0; i < MAX_LUAWLS; ++i) {
		if (luaWLs[i]) {
			lua_State* L = luaWLs[i];
			luaWLs[i] = NULL;
			if (luaWLsPipes)
				close(luaWLsPipes[i]);
			lua_close(L);
		}
	}
	exit(0);
}

static int luaW_signalgc(lua_State* L){
	for (int i = 0; i < MAX_LUAWLS; ++i) {
		if (luaWLs[i] == L) {
			luaWLs[i] = NULL;
			close(luaWLsPipes[i]);
			luaWLsPipes[i] = 0;
		}
	}
	return 0;
}

#define luaW_pushsignal(L, sig) lua_pushinteger(L, sig), lua_setglobal(L, #sig)

static void luaW_signal_handler(int signal) {
	for (int i = 0; i < MAX_LUAWLS; ++i) {
		if (luaWLsPipes[i]) {
			unsigned char data = (unsigned char)signal;
			int written = write(luaWLsPipes[i], &data, sizeof(data));
		}
	}
}

static int luaW_signal_handle(lua_State* L) {
	signal(luaL_checkinteger(L, 1), strcmp(luaL_optstring(L,2,"custom"), "default") == 0 ? SIG_DFL : luaW_signal_handler);
	return 0;
}

int luaW_signal(lua_State* L) {
	int i = 0;
	for (i = 0; i < MAX_LUAWLS && luaWLs[i]; ++i);
	if (i == MAX_LUAWLS) {
		lua_pushstring(L, "error signaling lua: too many luas");
		return -1;
	}
	int pipes[2]={0};
	if (pipe(pipes)) {
		lua_pushfstring(L, "error signaling lua: can't create pipes: %s", strerror(errno));
		return -1;
	}
	luaWLs[i] = L;
	luaWLsPipes[i] = pipes[1];
	signal(SIGINT, luaW_exitsignal);
	signal(SIGTERM, luaW_exitsignal);
	signal(SIGPIPE, SIG_IGN);
	lua_newtable(L);
	lua_newtable(L);
	lua_pushcfunction(L, luaW_signalgc);
	lua_setfield(L, -2, "__gc");
	lua_setmetatable(L, -2);
	luaL_ref(L, LUA_REGISTRYINDEX);
	f_stream_new(L, pipes[0], -1);
	lua_setglobal(L, "SIGNALFD");
	luaW_pushsignal(L, SIGHUP); luaW_pushsignal(L, SIGINT); luaW_pushsignal(L, SIGQUIT); luaW_pushsignal(L, SIGILL); luaW_pushsignal(L, SIGTRAP); luaW_pushsignal(L, SIGABRT); luaW_pushsignal(L, SIGBUS);
	luaW_pushsignal(L, SIGFPE); luaW_pushsignal(L, SIGKILL); luaW_pushsignal(L, SIGUSR1); luaW_pushsignal(L, SIGSEGV); luaW_pushsignal(L, SIGUSR2); luaW_pushsignal(L, SIGPIPE); luaW_pushsignal(L, SIGALRM);
	luaW_pushsignal(L, SIGTERM); luaW_pushsignal(L, SIGSTKFLT); luaW_pushsignal(L, SIGCHLD); luaW_pushsignal(L, SIGCONT); luaW_pushsignal(L, SIGSTOP); luaW_pushsignal(L, SIGTSTP); luaW_pushsignal(L, SIGTTIN);
	luaW_pushsignal(L, SIGTTOU); luaW_pushsignal(L, SIGURG); luaW_pushsignal(L, SIGXCPU); luaW_pushsignal(L, SIGXFSZ); luaW_pushsignal(L, SIGVTALRM); luaW_pushsignal(L, SIGPROF); luaW_pushsignal(L, SIGWINCH);
	luaW_pushsignal(L, SIGIO); luaW_pushsignal(L, SIGPWR); luaW_pushsignal(L, SIGSYS); luaW_pushsignal(L, SIGRTMIN); 
	lua_pushcfunction(L, luaW_signal_handle);
	lua_setglobal(L, "SIGNAL");
	return 0;
}


#define luaW_requiref(L, module, func) int func(lua_State* L); luaL_requiref(L, module, func, 0), lua_pop(L, 1);
