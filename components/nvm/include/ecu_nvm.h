/**
 * @file ecu_nvm.h
 * @brief Synchronous, versioned persistent records on Zephyr NVS.
 */
#ifndef ZEPHYRECU_NVM_H_
#define ZEPHYRECU_NVM_H_

#include <stddef.h>
#include <stdint.h>

/**
 * @defgroup ecu_nvm Persistent data (ecu_nvm)
 * @brief Versioned records in an exclusive flash partition (Devicetree alias `ecu-nvm`).
 *
 * Each record is stored as one NVS entry: an 8-byte little-endian envelope
 * (magic `ECN1`, 16-bit version, 16-bit payload length) followed by the
 * payload, protected by the NVS data CRC. Reads validate the whole record
 * before copying anything to the caller.
 *
 * All functions are thread-context only (an ISR gets `-EWOULDBLOCK`),
 * serialized by one mutex and synchronous. Argument errors (`-EINVAL`) are
 * reported before the init state (`-EACCES`). Write and delete block on flash
 * operations: call them from a dedicated SWC thread, never from Task Manager
 * callbacks, CAN/UDS callbacks or the system workqueue.
 *
 * Enabled with `CONFIG_ECU_NVM` (default on native_sim and Arduino UNO Q).
 *
 * @see @ref md_docs_2components_2nvm "Persistent data"
 * @{
 */

/**
 * @name Record ID ranges
 * ID 0x0000 is invalid and 0xFFFF is reserved by NVS. Components allocate
 * fixed IDs within their range; there is no dynamic allocator.
 * @{
 */
#define ECU_NVM_FRAMEWORK_ID_MIN 0x0001U /**< First ID reserved for framework components. */
#define ECU_NVM_FRAMEWORK_ID_MAX 0x0fffU /**< Last ID reserved for framework components. */
#define ECU_NVM_SWC_ID_MIN       0x1000U /**< First ID for application SWCs. */
#define ECU_NVM_SWC_ID_MAX       0xfffeU /**< Last ID for application SWCs. */
/** @} */

/**
 * @brief Mount the NVS file system on the `ecu-nvm` partition.
 *
 * Explicit and idempotent (0 after a previous success). A failed mount can be
 * retried. Storage is never formatted or cleared automatically.
 *
 * @retval 0            Mounted.
 * @retval -ENODEV      Partition or flash device unavailable, or unsupported geometry
 *                      (page size, sector count, write block size, payload size).
 * @retval -EBADMSG     NVS found inconsistent data while mounting.
 * @retval -EIO         Flash driver failure.
 * @retval -EWOULDBLOCK Called from an ISR.
 */
int ecu_nvm_init(void);

/**
 * @brief Read and validate one record.
 *
 * The payload is copied only after the complete record is validated; on any
 * error @p data is left untouched. Checks are made in this order: envelope
 * (magic, non-zero length matching the stored size), version, size.
 *
 * @param id               Record ID (not 0x0000 or 0xFFFF).
 * @param expected_version Version the caller understands (all 16 bits are used).
 * @param[out] data        Destination buffer.
 * @param expected_size    Payload size, 1..`CONFIG_ECU_NVM_MAX_PAYLOAD_SIZE`.
 *
 * @retval 0                Record copied.
 * @retval -EINVAL          Invalid ID, NULL @p data or size out of range.
 * @retval -EACCES          ecu_nvm_init() has not succeeded.
 * @retval -ENOENT          Record missing or deleted.
 * @retval -EBADMSG         Invalid envelope or NVS data CRC failure.
 * @retval -EPROTONOSUPPORT Stored version differs from @p expected_version (newer or older).
 * @retval -EMSGSIZE        Valid record with a different payload size.
 * @retval -EIO             Flash driver failure.
 * @retval -EWOULDBLOCK     Called from an ISR.
 */
int ecu_nvm_read(uint16_t id, uint16_t expected_version,
		 void *data, size_t expected_size);

/**
 * @brief Write one record synchronously.
 *
 * Writing a value identical to the stored one succeeds without a flash write
 * (NVS suppresses it). The caller keeps ownership of @p data, which must stay
 * stable until the function returns.
 *
 * @param id      Record ID (not 0x0000 or 0xFFFF).
 * @param version Payload format version.
 * @param data    Payload.
 * @param size    Payload size, 1..`CONFIG_ECU_NVM_MAX_PAYLOAD_SIZE`.
 *
 * @retval 0            Written (or unchanged).
 * @retval -EINVAL      Invalid ID, NULL @p data or size out of range.
 * @retval -EACCES      ecu_nvm_init() has not succeeded.
 * @retval -ENOSPC      NVS is full.
 * @retval -EBADMSG     NVS reported a data inconsistency.
 * @retval -EIO         Flash driver failure or short write.
 * @retval -EWOULDBLOCK Called from an ISR.
 */
int ecu_nvm_write(uint16_t id, uint16_t version, const void *data, size_t size);

/**
 * @brief Delete one record. Deleting an absent record succeeds.
 *
 * @param id Record ID (not 0x0000 or 0xFFFF).
 *
 * @retval 0            Deleted or already absent.
 * @retval -EINVAL      Invalid ID.
 * @retval -EACCES      ecu_nvm_init() has not succeeded.
 * @retval -ENOSPC      NVS is full (a delete writes a marker).
 * @retval -EBADMSG     NVS reported a data inconsistency.
 * @retval -EIO         Flash driver failure.
 * @retval -EWOULDBLOCK Called from an ISR.
 */
int ecu_nvm_delete(uint16_t id);

/** @} */

#endif
