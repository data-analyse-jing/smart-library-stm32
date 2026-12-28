#include "reader_auth.h"

typedef struct
{
    uint8_t uid[READER_UID_LEN];
    reader_role_t role;
    const char *reader_id;
    const char *reader_name;
} reader_record_t;

/*
 * 已在板级采集的五张 S50 白卡：A/B 为早期登记，C/D/E 用于多人预约排队演示。
 * 后续接入正式读者数据时，可把这张表替换为 Flash/SD 卡中的读者记录。
 */
static const reader_record_t s_reader_table[] =
{
    {
        {0x29U, 0x12U, 0xA3U, 0xE7U},
        READER_ROLE_TEACHER,
        "R2026001",
        "TEACHER-A"
    },
    {
        {0x91U, 0x71U, 0x69U, 0xDBU},
        READER_ROLE_STUDENT,
        "R2026002",
        "STUDENT-B"
    },
    {
        {0x0EU, 0x46U, 0x2AU, 0xA1U},
        READER_ROLE_STUDENT,
        "R2026003",
        "STUDENT-C"
    },
    {
        {0x2CU, 0xA5U, 0x3CU, 0x1CU},
        READER_ROLE_STUDENT,
        "R2026004",
        "STUDENT-D"
    },
    {
        {0x43U, 0x4BU, 0xAEU, 0xF5U},
        READER_ROLE_STUDENT,
        "R2026005",
        "STUDENT-E"
    }
};

static uint8_t reader_uid_equal(const uint8_t *uid_a, const uint8_t *uid_b)
{
    uint8_t index;

    for (index = 0U; index < READER_UID_LEN; index++)
    {
        if (uid_a[index] != uid_b[index])
        {
            return 0U;
        }
    }

    return 1U;
}

reader_auth_result_t reader_authenticate(const uint8_t uid[READER_UID_LEN])
{
    static const reader_auth_result_t unknown_result =
    {
        READER_AUTH_UNKNOWN,
        READER_ROLE_STUDENT,
        "--",
        "UNKNOWN"
    };
    uint32_t index;

    if (uid == 0)
    {
        return unknown_result;
    }

    for (index = 0U;
         index < (sizeof(s_reader_table) / sizeof(s_reader_table[0]));
         index++)
    {
        if (reader_uid_equal(uid, s_reader_table[index].uid) != 0U)
        {
            reader_auth_result_t result;

            result.status = READER_AUTH_OK;
            result.role = s_reader_table[index].role;
            result.reader_id = s_reader_table[index].reader_id;
            result.reader_name = s_reader_table[index].reader_name;
            return result;
        }
    }

    return unknown_result;
}
