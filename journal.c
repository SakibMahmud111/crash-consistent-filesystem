#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <time.h>



#define FS_MAGIC 0x56534653U
#define JOURNAL_MAGIC 0x4A524E4CU  // "JRNL"


#define BLOCK_SIZE 4096U
#define INODE_SIZE 128U
#define JOURNAL_BLOCK_IDX 1U

#define JOURNAL_BLOCKS 16U
#define INODE_BLOCKS 2U
#define DATA_BLOCKS 64U
#define INODE_BMAP_IDX (JOURNAL_BLOCK_IDX + JOURNAL_BLOCKS)


#define DATA_BMAP_IDX (INODE_BMAP_IDX + 1U)
#define INODE_START_IDX (DATA_BMAP_IDX + 1U)
#define DATA_START_IDX (INODE_START_IDX + INODE_BLOCKS)
#define TOTAL_BLOCKS (DATA_START_IDX + DATA_BLOCKS)
#define DIRECT_POINTERS 8U


#define DEFAULT_IMAGE "vsfs.img"
#define INODE_TYPE_FREE 0
#define INODE_TYPE_FILE 1
#define INODE_TYPE_DIR  2

#define REC_TYPE_DATA   1

#define REC_TYPE_COMMIT 2

struct superblock {
    uint32_t magic;
    uint32_t block_size;
    uint32_t total_blocks;
    uint32_t inode_count;
    uint32_t journal_block;
    uint32_t inode_bitmap;
    uint32_t data_bitmap;
    uint32_t inode_start;
    uint32_t data_start;
    uint8_t  _pad[128 - 9 * 4];
};

struct inode {
    uint16_t type;
    uint16_t links;
    uint32_t size;
    uint32_t direct[DIRECT_POINTERS];
    uint32_t ctime;
    uint32_t mtime;
    uint8_t _pad[128 -(2+2+4+DIRECT_POINTERS*4+4+4)];
};

struct dirent {
    uint32_t inode;
    char name[28];
};

struct journal_header {
    uint32_t magic;
    uint32_t nbytes_used;
    uint8_t _pad[128 - 2 * 4];
};

struct rec_header {
    uint32_t type;
    uint32_t size;
};

struct data_record {
    struct rec_header header;
    uint32_t block_no;
    uint8_t block_data[BLOCK_SIZE];
};

_Static_assert(sizeof(struct superblock) == 128, "superblock size");
_Static_assert(sizeof(struct inode) == 128, "inode size");
_Static_assert(sizeof(struct dirent) == 32, "dirent size");
_Static_assert(sizeof(struct journal_header) == 128, "journal header size");

static void die(const char *msg) {
    perror(msg);
    exit(EXIT_FAILURE);
}



static void pread_block(int fd, uint32_t block_index, void *buf) {
    off_t offset = (off_t)block_index * BLOCK_SIZE;
    ssize_t n = pread(fd, buf, BLOCK_SIZE, offset);
    if (n != (ssize_t)BLOCK_SIZE) {
        die("pread");
    }
}

static void pwrite_block(int fd, uint32_t block_index, const void *buf) {
    off_t offset = (off_t)block_index * BLOCK_SIZE;
    ssize_t n = pwrite(fd, buf, BLOCK_SIZE, offset);
    if (n != (ssize_t)BLOCK_SIZE) {
        die("pwrite");
    }
}



static int bitmap_test(const uint8_t *bitmap, uint32_t index) {
    return (bitmap[index / 8] >> (index % 8)) & 0x1;
}

static void bitmap_set(uint8_t *bitmap, uint32_t index) {
    bitmap[index / 8] |= (uint8_t)(1U << (index % 8));
}
static uint32_t find_free_inode(const uint8_t *inode_bitmap, uint32_t inode_count) {
    for (uint32_t i = 0; i < inode_count; i++) {
        if (!bitmap_test(inode_bitmap, i)) {
            return i;
        }
    }
    return (uint32_t)-1;
}

static uint32_t find_free_data_block(const uint8_t *data_bitmap) {
    for (uint32_t i = 0; i < DATA_BLOCKS; i++) {
        if (!bitmap_test(data_bitmap, i)) {
            return i;
        }
    }
    return (uint32_t)-1;
}

static void append_data_record(uint8_t *journal, uint32_t *offset, uint32_t block_no, const void *block_data) {
    struct data_record rec;
    rec.header.type = REC_TYPE_DATA;
    rec.header.size = sizeof(struct data_record);
    rec.block_no = block_no;
    memcpy(rec.block_data, block_data, BLOCK_SIZE);
    
    memcpy(journal + *offset, &rec, sizeof(rec));
    *offset += sizeof(rec);
}

static void append_commit_record(uint8_t *journal, uint32_t *offset) {
    struct rec_header commit;
    commit.type = REC_TYPE_COMMIT;
    commit.size = sizeof(struct rec_header);
    
    memcpy(journal + *offset, &commit, sizeof(commit));
    *offset += sizeof(commit);
}


static void cmd_create(int fd, const char *filename) {
    struct superblock sb;
    pread_block(fd, 0, &sb);
    
    uint32_t inode_count = sb.inode_count;
    
    //read journal
    uint8_t journal[JOURNAL_BLOCKS * BLOCK_SIZE];
    for (uint32_t i = 0; i < JOURNAL_BLOCKS; i++) {
        pread_block(fd, JOURNAL_BLOCK_IDX + i, journal + i * BLOCK_SIZE);
    }
    
    struct journal_header *jh = (struct journal_header *)journal;
    if (jh->magic != JOURNAL_MAGIC) {
        jh->magic = JOURNAL_MAGIC;
        jh->nbytes_used = sizeof(struct journal_header);
    }
    
    //read bitmaps
    uint8_t inode_bitmap[BLOCK_SIZE];
    uint8_t data_bitmap[BLOCK_SIZE];
    pread_block(fd, INODE_BMAP_IDX, inode_bitmap);
    pread_block(fd, DATA_BMAP_IDX, data_bitmap);
    
    //read inode table
    uint8_t inode_blocks[INODE_BLOCKS * BLOCK_SIZE];
    for (uint32_t i = 0; i < INODE_BLOCKS; i++) {
        pread_block(fd, INODE_START_IDX + i, inode_blocks + i * BLOCK_SIZE);
    }
    struct inode *inodes = (struct inode *)inode_blocks;
    
    //count existing transactions and apply pending changes from journal
    uint32_t num_transactions = 0;
    uint32_t scan_offset = sizeof(struct journal_header);
    while (scan_offset < jh->nbytes_used) {
        if (scan_offset + sizeof(struct rec_header) > jh->nbytes_used) break;
        
        struct rec_header *rh = (struct rec_header *)(journal + scan_offset);
        
        if (rh->type == REC_TYPE_COMMIT) {
            num_transactions++;
            scan_offset += rh->size;
        } else if (rh->type == REC_TYPE_DATA) {
            if (scan_offset + rh->size > jh->nbytes_used) break;
            
            struct data_record *dr = (struct data_record *)(journal + scan_offset);
            //update our in-memory structures with journaled changes
            if (dr->block_no == INODE_BMAP_IDX) {
                memcpy(inode_bitmap, dr->block_data, BLOCK_SIZE);
            } else if (dr->block_no == DATA_BMAP_IDX) {
                memcpy(data_bitmap, dr->block_data, BLOCK_SIZE);
            } else if (dr->block_no >= INODE_START_IDX && dr->block_no < INODE_START_IDX + INODE_BLOCKS) {
                //update inode table block
                uint32_t inode_block_idx = dr->block_no - INODE_START_IDX;
                memcpy(inode_blocks + inode_block_idx * BLOCK_SIZE, dr->block_data, BLOCK_SIZE);
            }
            scan_offset += rh->size;
        } else {
            break; //unknown record type
        }
    }
    
    //check transaction limit
    if (num_transactions >= 4) {
        fprintf(stderr, "Journal has 4 transactions, run install first\n");
        exit(EXIT_FAILURE);
    }
    
    //finding root directory (inode 0)
    if (inodes[0].type != INODE_TYPE_DIR) {
        fprintf(stderr, "Root inode is not a directory\n");
        exit(EXIT_FAILURE);
    }
    
    //read root directory data block
    uint32_t root_data_block = inodes[0].direct[0];
    uint8_t root_dir_data[BLOCK_SIZE];
    pread_block(fd, root_data_block, root_dir_data);
    
    //apply root directory changes from journal
    scan_offset = sizeof(struct journal_header);
    while (scan_offset < jh->nbytes_used) {
        if (scan_offset + sizeof(struct rec_header) > jh->nbytes_used) break;
        
        struct rec_header *rh = (struct rec_header *)(journal + scan_offset);
        
        if (rh->type == REC_TYPE_DATA) {
            if (scan_offset + rh->size > jh->nbytes_used) break;
            
            struct data_record *dr = (struct data_record *)(journal + scan_offset);
            if (dr->block_no == root_data_block) {
                memcpy(root_dir_data, dr->block_data, BLOCK_SIZE);
            }
            scan_offset += rh->size;
        } else if (rh->type == REC_TYPE_COMMIT) {
            scan_offset += rh->size;
        } else {
            break;
        }
    }
    


    struct dirent *dirents = (struct dirent *)root_dir_data;
    
    //count existing entries (should have at least "." and "..")
    uint32_t max_entries = BLOCK_SIZE / sizeof(struct dirent);
    uint32_t num_entries = 0;
    int has_dot = 0, has_dotdot = 0;
    
    for (uint32_t i = 0; i < max_entries; i++) {
        if (dirents[i].inode != 0 || dirents[i].name[0] != '\0') {
            num_entries = i + 1;
            
            //check for existing file with same name
            if (strcmp(dirents[i].name, filename) == 0) {
                fprintf(stderr, "File '%s' already exists\n", filename);
                exit(EXIT_FAILURE);
            }
            
            // Track . and ..
            if (strcmp(dirents[i].name, ".") == 0) has_dot = 1;
            if (strcmp(dirents[i].name, "..") == 0) has_dotdot = 1;
        }
    }
    //verify that . and .. exist
    if (!has_dot || !has_dotdot) {
        fprintf(stderr, "Root directory missing . or .. entries\n");
        exit(EXIT_FAILURE);
    }
    //find free inode
    uint32_t new_inode_idx = find_free_inode(inode_bitmap, inode_count);
    if (new_inode_idx == (uint32_t)-1) {
        fprintf(stderr, "No free inodes\n");
        exit(EXIT_FAILURE);
    }
    

    //find free directory entry slot
    uint32_t free_slot = num_entries;
    if (free_slot >= max_entries) {
        fprintf(stderr, "Root directory is full\n");
        exit(EXIT_FAILURE);
    }
    
    //check journal space
    uint32_t needed_space = sizeof(struct data_record) * (1 + 1 + INODE_BLOCKS + 1) + sizeof(struct rec_header);
    if (jh->nbytes_used + needed_space > JOURNAL_BLOCKS * BLOCK_SIZE) {
        fprintf(stderr, "Journal is full, run install first\n");
        exit(EXIT_FAILURE);
    }
    
    //update inode bitmap only
    bitmap_set(inode_bitmap, new_inode_idx);
    
    //create new inode for the file
    memset(&inodes[new_inode_idx], 0, sizeof(struct inode));
    inodes[new_inode_idx].type = INODE_TYPE_FILE;
    inodes[new_inode_idx].links = 1;
    inodes[new_inode_idx].size = 0;  //empty file initially
    inodes[new_inode_idx].direct[0] = 0;  //no data blocks yet for empty file
    time_t now = time(NULL);
    inodes[new_inode_idx].ctime = (uint32_t)now;
    inodes[new_inode_idx].mtime = (uint32_t)now;
    

    //add new directory entry
    dirents[free_slot].inode = new_inode_idx;
    memset(dirents[free_slot].name, 0, sizeof(dirents[free_slot].name));
    strncpy(dirents[free_slot].name, filename, sizeof(dirents[free_slot].name) - 1);
    //update root inode size
    uint32_t new_num_entries = free_slot + 1;
    inodes[0].size = new_num_entries * sizeof(struct dirent);
    inodes[0].mtime = (uint32_t)now;
    //root link count stays at 2 (for "." and "..")
    
    //append to journal
    uint32_t offset = jh->nbytes_used;
    
    //inode bitmap
    append_data_record(journal, &offset, INODE_BMAP_IDX, inode_bitmap);
    
    //data bitmap
    append_data_record(journal, &offset, DATA_BMAP_IDX, data_bitmap);
    
    //inode table blocks
    for (uint32_t i = 0; i < INODE_BLOCKS; i++) {
        append_data_record(journal, &offset, INODE_START_IDX + i, inode_blocks + i * BLOCK_SIZE);
    }
    
    //root directory data block
    append_data_record(journal, &offset, root_data_block, root_dir_data);
    
    //commit
    append_commit_record(journal, &offset);
    //updating journal header
    jh->nbytes_used = offset;
    
    //writing journal back
    for (uint32_t i = 0; i < JOURNAL_BLOCKS; i++) {
        pwrite_block(fd, JOURNAL_BLOCK_IDX + i, journal + i * BLOCK_SIZE);
    }
    printf("Logged creation of '%s' to journal\n", filename);
}

static void cmd_install(int fd) {
    //read journal
    uint8_t journal[JOURNAL_BLOCKS * BLOCK_SIZE];
    for (uint32_t i = 0; i < JOURNAL_BLOCKS; i++) {
        pread_block(fd, JOURNAL_BLOCK_IDX + i, journal + i * BLOCK_SIZE);
    }
    


    struct journal_header *jh = (struct journal_header *)journal;
    if (jh->magic != JOURNAL_MAGIC) {
        printf("Journal is empty or uninitialized\n");
        return;
    }
    uint32_t offset = sizeof(struct journal_header);
    
    
    uint32_t transactions_installed = 0;
    

    while (offset < jh->nbytes_used) {
        //start a transaction
        uint32_t txn_start = offset;
        int found_commit = 0;
        
        //scan until we find commit or no space
        uint32_t scan_offset = offset;
        while (scan_offset < jh->nbytes_used) {
            if (scan_offset + sizeof(struct rec_header) > jh->nbytes_used) {
                break;
            }
            struct rec_header *rh = (struct rec_header *)(journal + scan_offset); 
            if (rh->type == REC_TYPE_COMMIT) {
                found_commit = 1;
                scan_offset += rh->size;
                break;
            } else if (rh->type == REC_TYPE_DATA) {
                if (scan_offset + rh->size > jh->nbytes_used) {
                    break;
                }
                scan_offset += rh->size;
            } else {
                //unknown record type
                break;
            }
        }
        
        if (!found_commit) {
            //incomplete transaction
            printf("Incomplete transaction found at offset %u, discarding\n", txn_start);
            break;
        }
        
        //install this transaction
        offset = txn_start;
        while (offset < scan_offset) {
            struct rec_header *rh = (struct rec_header *)(journal + offset);
            
            if (rh->type == REC_TYPE_DATA) {
                struct data_record *dr = (struct data_record *)(journal + offset);
                pwrite_block(fd, dr->block_no, dr->block_data);
            }
            
            offset += rh->size;
        }
        
        transactions_installed++;
        offset = scan_offset;
    }
    
    //journal clear
    memset(journal, 0, sizeof(journal));
    jh = (struct journal_header *)journal;
    jh->magic = JOURNAL_MAGIC;
    jh->nbytes_used = sizeof(struct journal_header);
    


    for (uint32_t i = 0; i < JOURNAL_BLOCKS; i++) {
        pwrite_block(fd, JOURNAL_BLOCK_IDX + i, journal + i * BLOCK_SIZE);
    }
    printf("Installed 1 commited transaction from journal\n");
}

int main(int argc, char *argv[]) {
    if (argc < 2) {
        //no command provided - show usage
        printf("No command given\n");
        return EXIT_FAILURE;
    }
    const char *cmd = argv[1];
    

    if (strcmp(cmd, "create") == 0) {
        if (argc < 3) {
            printf("No file name given\n");
            return EXIT_FAILURE;
        }
        const char *filename = argv[2];
        const char *image = (argc > 3) ? argv[3] : DEFAULT_IMAGE;
        
        int fd = open(image, O_RDWR);
        if (fd < 0) {
            die("open");
        }
        cmd_create(fd, filename);
        
        if (close(fd) < 0) {
            die("close");
        }
    } else if (strcmp(cmd, "install") == 0) {
        //install command
        const char *image = (argc > 2) ? argv[2] : DEFAULT_IMAGE;
        
        int fd = open(image, O_RDWR);
        if (fd < 0) {
            die("open");
        }
        
        cmd_install(fd);
        
        if (close(fd) < 0) {
            die("close");
        }
    } else {
        //unknown command
        printf("Unknown command: \n");
        return EXIT_FAILURE;
    }
    
    return EXIT_SUCCESS;
}