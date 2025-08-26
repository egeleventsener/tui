// ft_api.h
// Adapt this header to match your project's networking API.
// The TUI calls only these functions. Do not change your networking code;
// instead, provide either this header mapping to your existing functions,
// or include your own header before this one and define FT_API_DEFINED.

#ifndef FT_API_H
#define FT_API_H

#include <stddef.h>
#include <stdint.h>

// Progress callback used by upload/download. You may ignore it if unsupported.
typedef void (*ft_progress_cb)(unsigned long long sent, unsigned long long total, void* user);

// Listing callback for remote_list_cb. Call once per entry.
typedef void (*ft_list_cb)(const char* name, unsigned long long size, int is_dir, long long mtime_sec, void* user);

// If your project already defines compatible prototypes, define FT_API_DEFINED before including this file.
#ifndef FT_API_DEFINED

#ifdef __cplusplus
extern "C" {
#endif

// Return 0 on success, nonzero on error.
// Remote list: iterate files under 'remote_path', invoking cb(...) for each entry.
// mtime_sec is a Unix timestamp in seconds.
int remote_list_cb(const char* remote_path, ft_list_cb cb, void* user);

// Create a directory named 'name' inside 'remote_path'.
int remote_mkdir(const char* remote_path, const char* name);

// Rename 'oldname' to 'newname' inside 'remote_path'.
int remote_rename(const char* remote_path, const char* oldname, const char* newname);

// Recursively delete 'name' inside 'remote_path'.
int remote_delete_recursive(const char* remote_path, const char* name);

// Upload local file at 'local_path' into remote directory 'remote_dir'.
// If your upload supports progress, call cb(sent,total,user) periodically.
// If not, ignore cb and pass 0 for total.
int upload_file(const char* local_path, const char* remote_dir, ft_progress_cb cb, void* user);

// Download remote file at 'remote_path' into local directory 'local_dir'.
// Call progress cb as with upload_file if supported.
int download_file(const char* remote_path, const char* local_dir, ft_progress_cb cb, void* user);

#ifdef __cplusplus
} // extern "C"
#endif

#endif // FT_API_DEFINED

#endif // FT_API_H
