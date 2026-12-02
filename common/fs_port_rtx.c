/**
 * @file fs_port_rl_fs.c
 * @brief File system abstraction layer (RL-FlashFS)
 *
 * @section License
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Copyright (C) 2010-2024 Oryx Embedded SARL. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 *
 * @author Oryx Embedded SARL (www.oryx-embedded.com)
 * @version 2.4.4
 **/

//Dependencies
#include <string.h>
#include "fs_port.h"
#if 1
   #include "fs_port_rtx.h"
   #include <File_Config.h>
#else
   #include "fs_port_rl_fs.h"
#endif
#include "str.h"
#include "path.h"
#include "error.h"
#include "debug.h"

/* [26/11/20] 종전 static FsDir dirTable 1개를 모든 FTP 접속이 공유 → LIST 가 겹치면 ffind 커서(info.fileID)를
 *  서로 덮어써 항목 누락·중복(confWebApp PQ 탭 전환 시 qw 파일 1개만 보임, 재현 확인). 또 fsCloseDir 가 이 static 을
 *  osFreeMem(=free) 해 힙 손상 위험. → fsOpenDir 마다 osAllocMem, fsCloseDir 에서 해제 */

/* [26/12/02] NOR 조각 모음(src/FS.c fsDefragRun) 과의 충돌 방지 — 조각 모음은 fsFileLock 을 잡고,
 *  FTP 가 열어 둔 파일이 하나라도 있으면(fsOpenHold) 보류한다. 그래서 열기·닫기·삭제·이름 바꾸기를 같은 잠금 안에서 한다
 *  (전송 중 fread/fwrite 는 열린 수로 보호 — 잠그지 않음). meter.h 를 포함하지 않으려고 여기서 선언 */
extern void fsFileLock(void);
extern void fsFileUnlock(void);
extern void fsOpenHold(int delta);


/**
 * @brief File system initialization
 * @return Error code
 **/

__weak_func error_t fsInit(void)
{
   error_t error;
   int status;

#ifndef HWV1
   status = finit("M0:");
#else
   /* HWV1: SF0_DEF=1 → 기본 드라이브 S: (SPIFI NOR) */
   status = finit(NULL);
#endif

   //On success, fsOK is returned
   if(status == 0)
   {
      error = NO_ERROR;
   }
   else
   {
      error = ERROR_FAILURE;
   }

   //Return status code
   return error;
}


/**
 * @brief Check whether a file exists
 * @param[in] path NULL-terminated string specifying the filename
 * @return The function returns TRUE if the file exists. Otherwise FALSE is returned
 **/

bool_t fsFileExists(const char_t *path)
{
   int status;
   FINFO fileInfo;
   bool_t found;
	
	printf("%s --> %s\n", __FUNCTION__, path);

   //Initialize flag
   found = FALSE;

   //Make sure the pathname is valid
   if(path != NULL)
   {
      //The fileID field must be initialized to zero
      fileInfo.fileID = 0;
      //Find the specified path name
      status = ffind(path, &fileInfo);

      //Check status code
      if(status == 0 && !(fileInfo.attrib & 0x10))
      {
         found = TRUE;
      }
   }

   //The function returns TRUE if the file exists
   return found;
}


/**
 * @brief Retrieve the size of the specified file
 * @param[in] path NULL-terminated string specifying the filename
 * @param[out] size Size of the file in bytes
 * @return Error code
 **/

error_t fsGetFileSize(const char_t *path, uint32_t *size)
{
   int status;
   FINFO fileInfo;
   char *p;

	//printf("%s --> %s\n", __FUNCTION__, path);

   //Check parameters
   if(path == NULL || size == NULL)
      return ERROR_INVALID_PARAMETER;

   // '/' => '\\' 변환: flat EFS의 ffind는 '/' 경로를 못 찾아 실패한다(fsOpenFile은 동일 변환 후 fopen).
   //   FTP SIZE가 "/xxxx.d"를 넘겨 ffind 실패 → 550 → 파일 크기 0 표시되던 문제 수정.
   for (p = (char *)path; *p != 0; p++) {
      if (*p == '/') *p = '\\';
   }

   //The fileID field must be initialized to zero
   fileInfo.fileID = 0;
   //Find the specified path name
   status = ffind(path, &fileInfo);

   //Any error to report?
   if(status != 0)
      return ERROR_FAILURE;

   //Return the size of the file
   *size = fileInfo.size;

   //Successful processing
   return NO_ERROR;
}


/**
 * @brief Retrieve the attributes of the specified file
 * @param[in] path NULL-terminated string specifying the filename
 * @param[out] fileStat File attributes
 * @return Error code
 **/

error_t fsGetFileStat(const char_t *path, FsFileStat *fileStat)
{
   int status;
   FINFO fileInfo;
	
	//printf("%s --> %s\n", __FUNCTION__, path);

   //Check parameters
   if(path == NULL || fileStat == NULL)
      return ERROR_INVALID_PARAMETER;

   //The fileID field must be initialized to zero
   fileInfo.fileID = 0;
   //Find the specified path name
   status = ffind(path, &fileInfo);

   //Any error to report?
   if(status != 0)
      return ERROR_FAILURE;

   //Clear file attributes
   osMemset(fileStat, 0, sizeof(FsFileStat));

   //File attributes
   fileStat->attributes = fileInfo.attrib;
   //File size
   fileStat->size = fileInfo.size;

   //Time of last modification
   fileStat->modified.year = fileInfo.time.year;
   fileStat->modified.month = fileInfo.time.mon;
   fileStat->modified.day = fileInfo.time.day;
   fileStat->modified.hours = fileInfo.time.hr;
   fileStat->modified.minutes = fileInfo.time.min;
   fileStat->modified.seconds = fileInfo.time.sec;
   fileStat->modified.milliseconds = 0;

   //Make sure the date is valid
   fileStat->modified.month = MAX(fileStat->modified.month, 1);
   fileStat->modified.month = MIN(fileStat->modified.month, 12);
   fileStat->modified.day = MAX(fileStat->modified.day, 1);
   fileStat->modified.day = MIN(fileStat->modified.day, 31);

   //Successful processing
   return NO_ERROR;
}


/**
 * @brief Rename the specified file
 * @param[in] oldPath NULL-terminated string specifying the pathname of the file to be renamed
 * @param[in] newPath NULL-terminated string specifying the new filename
 * @return Error code
 **/

error_t fsRenameFile(const char_t *oldPath, const char_t *newPath)
{
   error_t error;
   int status;
   const char_t *newName;

   //Check parameters
   if(oldPath == NULL || newPath == NULL)
      return ERROR_INVALID_PARAMETER;

   //Rename the specified file
   fsFileLock();
   status = frename(oldPath, newPath);
   fsFileUnlock();

   //On success, fsOK is returned
   if(status == 0)
   {
      error = NO_ERROR;
   }
   else
   {
      error = ERROR_FAILURE;
   }

   //Return status code
   return error;
}


/**
 * @brief Delete a file
 * @param[in] path NULL-terminated string specifying the filename
 * @return Error code
 **/

error_t fsDeleteFile(const char_t *path)
{
   error_t error;
   int status;
	char *p = (char *)path;
	
   // '/' => '\\'로 변환한다
   while (*p != NULL) {
      if(*p == '/') *p = '\\';
      p++;
   }
	
	printf("%s --> %s\n", __FUNCTION__, path);
	
   //Make sure the pathname is valid
   if(path == NULL)
      return ERROR_INVALID_PARAMETER;

   //Delete the specified file
   fsFileLock();
   status = fdelete(path);
   fsFileUnlock();

   //On success, fsOK is returned
   if(status == 0)
   {
      error = NO_ERROR;
   }
   else
   {
      error = ERROR_FAILURE;
   }

   //Return status code
   return error;
}


/**
 * @brief Open the specified file for reading or writing
 * @param[in] path NULL-terminated string specifying the filename
 * @param[in] mode Type of access permitted (FS_FILE_MODE_READ,
 *   FS_FILE_MODE_WRITE or FS_FILE_MODE_CREATE)
 * @return File handle
 **/

FsFile *fsOpenFile(const char_t *path, uint_t mode)
{
   char_t s[4];
   char *p = (char *)path;
   //File pointer
   FILE *fp = NULL;
	
	printf("%s --> %s\n", __FUNCTION__, path);
   
   // '/' => '\\'로 변환한다
   while (*p != NULL) {
      if(*p == '/') *p = '\\';
      p++;
   }

   //Make sure the pathname is valid
   if(path == NULL)
      return NULL;

   //Check file access mode
   if(mode & FS_FILE_MODE_WRITE)
   {
      osStrcpy(s, "wb");
   }
   else
   {
      osStrcpy(s, "rb");
   }

   //Open the specified file
   fsFileLock();
   fp = fopen(path, s);
   if (fp != NULL)
      fsOpenHold(1);
   fsFileUnlock();

   //Return a handle to the file
   return fp;
}


/**
 * @brief Move to specified position in file
 * @param[in] file Handle that identifies the file
 * @param[in] offset Number of bytes to move from origin
 * @param[in] origin Position used as reference for the offset (FS_SEEK_SET,
 *   FS_SEEK_CUR or FS_SEEK_END)
 * @return Error code
 **/

error_t fsSeekFile(FsFile *file, int_t offset, uint_t origin)
{
   error_t error;
   int_t ret;

   //Make sure the file pointer is valid
   if(file == NULL)
      return ERROR_INVALID_PARAMETER;

   //The origin is used as reference for the offset
   if(origin == FS_SEEK_CUR)
   {
      //The offset is relative to the current file pointer
      origin = SEEK_CUR;
   }
   else if(origin == FS_SEEK_END)
   {
      //The offset is relative to the end of the file
      origin = SEEK_END;
   }
   else
   {
      //The offset is absolute
      origin = SEEK_SET;
   }

   //Move read/write pointer
   ret = fseek(file, offset, origin);

   //On success, zero is returned
   if(ret == 0)
   {
      error = NO_ERROR;
   }
   else
   {
      error = ERROR_FAILURE;
   }

   //Return status code
   return error;
}


/**
 * @brief Write data to the specified file
 * @param[in] file Handle that identifies the file to be written
 * @param[in] data Pointer to a buffer containing the data to be written
 * @param[in] length Number of data bytes to write
 * @return Error code
 **/

error_t fsWriteFile(FsFile *file, void *data, size_t length)
{
   error_t error;
   int_t n;

   //Make sure the file pointer is valid
   if(file == NULL)
      return ERROR_INVALID_PARAMETER;

   //Write data
   n = fwrite(data, sizeof(uint8_t), length, file);

   //The total number of elements successfully written is returned. If this
   //number differs from the count parameter, a writing error prevented the
   //function from completing
   if(n == length)
   {
      error = NO_ERROR;
   }
   else
   {
      error = ERROR_FAILURE;
   }

   //Return status code
   return error;
}


/**
 * @brief Read data from the specified file
 * @param[in] file Handle that identifies the file to be read
 * @param[in] data Pointer to the buffer where to copy the data
 * @param[in] size Size of the buffer, in bytes
 * @param[out] length Number of data bytes that have been read
 * @return Error code
 **/

error_t fsReadFile(FsFile *file, void *data, size_t size, size_t *length)
{
   error_t error;
   int_t n;

   //Check parameters
   if(file == NULL || length == NULL)
      return ERROR_INVALID_PARAMETER;

   //No data has been read yet
   *length = 0;

   //Read data
   n = fread(data, sizeof(uint8_t), size, file);

   //The total number of elements successfully read is returned. If this
   //number differs from the count parameter, either a reading error occurred
   //or the end-of-file was reached while reading
   if(n != 0)
   {
      //Total number of data that have been read
      *length = n;

      //Successful processing
      error = NO_ERROR;
   }
   else
   {
      //Report an error
      error = ERROR_END_OF_FILE;
   }

   //Return status code
   return error;
}


/**
 * @brief Close a file
 * @param[in] file Handle that identifies the file to be closed
 **/

void fsCloseFile(FsFile *file)
{
   //Make sure the file pointer is valid
   if(file != NULL)
   {
      //Close the specified file
      fsFileLock();
      fclose(file);
      fsOpenHold(-1);
      fsFileUnlock();
   }
}


/**
 * @brief Check whether a directory exists
 * @param[in] path NULL-terminated string specifying the directory path
 * @return The function returns TRUE if the directory exists. Otherwise FALSE is returned
 **/

bool_t fsDirExists(const char_t *path)
{
   int status;
   FINFO fileInfo;
   bool_t found;
	char *p = (char *)path;
	
   //Initialize flag
   found = FALSE;
	
	printf("%s --> %s\n", __FUNCTION__, path);
	
	// 2025-2-21, '/' => '\\'로 변환한다
   while (*p != NULL) {
      if(*p == '/') *p = '\\';
      p++;
   }

   //Make sure the pathname is valid
   if(path != NULL)
   {
      //Root directory?
      if(osStrcmp(path, "/") == 0 || osStrcmp(path, "\\") == 0)
      {
         //The root directory always exists
         found = TRUE;
      }
      else
      {
         //The fileID field must be initialized to zero
         fileInfo.fileID = 0;
         //Find the specified path name
         status = ffind(path, &fileInfo);

         //Check status code
         if(status == 0)
         {            
            //Valid directory?
            if((fileInfo.attrib & 0x10) != 0)
            {
               found = TRUE;
            }
         }
      }
   }

   //The function returns TRUE if the directory exists
   return found;
}


/**
 * @brief Create a directory
 * @param[in] path NULL-terminated string specifying the directory path
 * @return Error code
 **/

error_t fsCreateDir(const char_t *path)
{
   error_t error;
   int status;

   error = ERROR_FAILURE;

   //Return status code
   return error;
}


/**
 * @brief Remove a directory
 * @param[in] path NULL-terminated string specifying the directory path
 * @return Error code
 **/

error_t fsRemoveDir(const char_t *path)
{
   error_t error;
   int status;

   error = ERROR_FAILURE;

   //Return status code
   return error;
}


/**
 * @brief Open a directory stream
 * @param[in] path NULL-terminated string specifying the directory path
 * @return Directory handle
 **/

FsDir *fsOpenDir(const char_t *path)
{
   FsDir *dir;
   char *p = (char *)path;

	printf("%s --> %s\n", __FUNCTION__, path);

   dir = osAllocMem(sizeof(FsDir));	/* 접속(LIST/NLST)마다 별도 디렉터리 커서 */
   if (dir == NULL)
      return NULL;
   osMemset(dir, 0, sizeof(FsDir));

   // '/' => '\\'로 변환한다
   while (*p != NULL) {
      if(*p == '/') *p = '\\';
      p++;
   }

   // path를 dir->path에 저장한다
   if(path == NULL || strcmp(path, "\\") == 0) {
      strcpy(dir->path, "*.*");
   }
   else {
      strcpy(dir->path, path);
      // 2025-2-21, RTX FS: dir 목록 요청시 DirName 뒤에  "\\*.*"가  추가한다
		strcat(dir->path, "\\*.*");
   }

   // OpenDir에서는 dir에 포함된 정보를 한번에 하나만 읽는다
   // 남은 정보는  ReadDir에서 읽는다
   dir->eof = 0;
   // directory명으로 ffind를 한 후 결과를 dir에 저장한다
   dir->info.fileID  = 0;
   if (ffind (dir->path, &dir->info) == 0) {
      return dir;
   }
   else {
      osFreeMem(dir);
      return NULL;
   }
}


/**
 * @brief Read an entry from the specified directory stream
 * @param[in] dir Handle that identifies the directory
 * @param[out] dirEntry Pointer to a directory entry
 * @return Error code
 **/

//[손상 파일명 판별] 비출력/제어/고위 바이트가 있으면 손상된 이름 → FTP LIST에서 skip 대상.
static int fsNameIsValid(const char *name)
{
   int i;
   unsigned char c;
   if (name == NULL || name[0] == 0)
      return 0;
   for (i = 0; i < FS_MAX_NAME_LEN && name[i] != 0; i++)
   {
      c = (unsigned char)name[i];
      if (c < 0x20 || c > 0x7E)
         return 0;
   }
   return 1;
}

error_t fsReadDir(FsDir *dir, FsDirEntry *dirEntry)
{
   error_t error;
   int status;
   FINFO fileInfo;

   //Check parameters
   if(dir == NULL || dirEntry == NULL)
      return ERROR_INVALID_PARAMETER;

   //Clear directory entry
   osMemset(dirEntry, 0, sizeof(FsDirEntry));

   //[손상 파일명 skip] 현재 엔트리 이름이 비정상(비출력 바이트 포함)이면 유효한 다음 엔트리까지 전진.
   //  파일 하나의 손상된 이름이 FTP 디렉터리 리스트 전체를 중단(426·연결끊김)시키던 문제 차단.
   while (!fsNameIsValid((const char *)dir->info.name))
   {
      if (dir->eof)
         return ERROR_END_OF_STREAM;
      if (ffind(dir->path, &dir->info) != 0)
      {
         dir->eof = 1;
         return ERROR_END_OF_STREAM;
      }
   }

	//printf("%s --> %s\n", __FUNCTION__, dir->info.name);
	
   // OpenDir에서 읽는 정보를 표시하고, 남은 파일정보를 하나 읽고  dir에 저장한다
   //Valid directory entry?
   //Copy the file name component
   strSafeCopy(dirEntry->name, (char *)dir->info.name, FS_MAX_NAME_LEN);

   //File attributes
   dirEntry->attributes = dir->info.attrib;
   //File size
   dirEntry->size = dir->info.size;

   //Time of last modification
   dirEntry->modified.year = dir->info.time.year;
   dirEntry->modified.month = dir->info.time.mon;
   dirEntry->modified.day = dir->info.time.day;
   dirEntry->modified.hours = dir->info.time.hr;
   dirEntry->modified.minutes = dir->info.time.min;
   dirEntry->modified.seconds = dir->info.time.sec;
   dirEntry->modified.milliseconds = 0;

   //Make sure the date is valid
   dirEntry->modified.month = MAX(dirEntry->modified.month, 1);
   dirEntry->modified.month = MIN(dirEntry->modified.month, 12);
   dirEntry->modified.day = MAX(dirEntry->modified.day, 1);
   dirEntry->modified.day = MIN(dirEntry->modified.day, 31);

   if (ffind(dir->path, &dir->info) == 0)
   {
      //Successful processing
      error = NO_ERROR;
   }
   else
   {
      if (dir->eof == 0) {
         dir->eof = 1;
         error = NO_ERROR;         
      }
      else {
         //End of the directory stream
         error = ERROR_END_OF_STREAM;
      }
   }

   //Return status code
   return error;
}


/**
 * @brief Close a directory stream
 * @param[in] dir Handle that identifies the directory to be closed
 **/

void fsCloseDir(FsDir *dir)
{
   //Make sure the directory pointer is valid
   if(dir != NULL)
   {
      //Release directory descriptor
      osFreeMem(dir);
   }
}
