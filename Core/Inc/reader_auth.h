#ifndef __READER_AUTH_H
#define __READER_AUTH_H

#ifdef __cplusplus
extern "C" {
#endif

#include "main.h"

#define READER_UID_LEN 4U

typedef enum
{
    READER_AUTH_UNKNOWN = 0,
    READER_AUTH_OK = 1
} reader_auth_status_t;

typedef enum
{
    READER_ROLE_STUDENT = 0,
    READER_ROLE_TEACHER = 1
} reader_role_t;

typedef struct
{
    reader_auth_status_t status;
    reader_role_t role;
    const char *reader_id;
    const char *reader_name;
} reader_auth_result_t;

/*
 * 按读者卡 UID 查询本地白名单。
 * 当前仅用于课程演示：Mifare 物理 UID 可被复制，不能替代密码、卡内密钥或第二认证因子。
 */
reader_auth_result_t reader_authenticate(const uint8_t uid[READER_UID_LEN]);

#ifdef __cplusplus
}
#endif

#endif /* __READER_AUTH_H */
