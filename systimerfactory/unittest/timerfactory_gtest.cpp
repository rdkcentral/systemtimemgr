



#include "Client_Mock.h"
#include <cstdlib>
#include <iterator>

#define _IRDKLOG_H_
#define RDK_LOG(level, module, format, ...) printf("[%s:%s]" format, #level, #module, __VA_ARGS__)
// Only for unit test
#define NTP_TIME_LOG_FMT "[%s:%d]:NTP Time Values, MaxValue = %d, Time in Sec = %ld, Time in Microsec = %ld, Estimated Error = %d, TAI = %ld \n"


#include "timerfactory.h"
#include "timerfactory.cpp"
#include "drmtimersrc.cpp"
#include "rdkdefaulttimesync.cpp"
using namespace std;
using namespace testing;




// ------------------- Test Cases -------------------

#define ASSERT_CAST_AND_DELETE(ptr, Type) \
    { auto p = dynamic_cast<Type*>(ptr); ASSERT_NE(p, nullptr); delete p; }

// createTimeSrc tests

TEST(TimerFactoryMockTest, CreateNtpTimeSrc) {
    ITimeSrc* src = createTimeSrc("ntp", "");
    ASSERT_CAST_AND_DELETE(src, NtpTimeSrc);
}

TEST(TimerFactoryMockTest, CreateSttTimeSrc) {
    ITimeSrc* src = createTimeSrc("stt", "");
    ASSERT_CAST_AND_DELETE(src, SttTimeSrc);
}

TEST(TimerFactoryMockTest, CreateRegularTimeSrc) {
    ITimeSrc* src = createTimeSrc("regular", "param");
    ASSERT_CAST_AND_DELETE(src, RegularTimeSrc);
}

TEST(TimerFactoryMockTest, CreateDrmTimeSrc) {
    ITimeSrc* src = createTimeSrc("drm", "/path");
    ASSERT_CAST_AND_DELETE(src, DrmTimeSrc);
}

/*#ifdef DTT_ENABLED
TEST(TimerFactoryMockTest, CreateDttTimeSrc) {
    ITimeSrc* src = createTimeSrc("dtt", "data");
    ASSERT_CAST_AND_DELETE(src, DttTimeSrc);
}
#endif*/

TEST(TimerFactoryMockTest, CreateInvalidTimeSrcReturnsNullptr) {
    ITimeSrc* src = createTimeSrc("unknown", "xyz");
    ASSERT_EQ(src, nullptr);
}

// createTimeSync tests

TEST(TimerFactoryMockTest, CreateTestTimeSync) {
    ITimeSync* sync = createTimeSync("test", "arg");
    ASSERT_CAST_AND_DELETE(sync, TestTimeSync);
}

class TestTimeSyncPathTest : public testing::Test {
protected:
    string directory;

    void SetUp() override {
        char pattern[] = "/tmp/testtimesync-XXXXXX";
        char* path = mkdtemp(pattern);
        ASSERT_NE(path, nullptr);
        directory = path;
        ASSERT_EQ(mkdir((directory + "/subdir").c_str(), 0700), 0);
        ofstream file(directory + "/outside");
        file << "unchanged\n";
        ASSERT_TRUE(file.good());
    }

    void TearDown() override {
        if (directory.empty())
            return;
        unlink((directory + "/subdir/clock.txt").c_str());
        unlink((directory + "/link").c_str());
        unlink((directory + "/outside").c_str());
        rmdir((directory + "/subdir").c_str());
        rmdir(directory.c_str());
    }

    string contents(const string& path) {
        ifstream file(path);
        return string(istreambuf_iterator<char>(file), istreambuf_iterator<char>());
    }
};

TEST_F(TestTimeSyncPathTest, WritesAndReplacesRegularNestedFile) {
    TestTimeSync sync(directory + "/subdir/clock.txt");
    sync.updateTime(1234567890);
    EXPECT_EQ(contents(directory + "/subdir/clock.txt"), "1234567890\n");
    sync.updateTime(42);
    EXPECT_EQ(contents(directory + "/subdir/clock.txt"), "42\n");
}

TEST_F(TestTimeSyncPathTest, RejectsIntermediateSymlink) {
    ASSERT_EQ(symlink(directory.c_str(), (directory + "/link").c_str()), 0);
    TestTimeSync sync(directory + "/link/outside");
    sync.updateTime(42);
    EXPECT_EQ(contents(directory + "/outside"), "unchanged\n");
}

TEST_F(TestTimeSyncPathTest, RejectsFinalSymlink) {
    ASSERT_EQ(symlink((directory + "/outside").c_str(),
        (directory + "/subdir/clock.txt").c_str()), 0);
    TestTimeSync sync(directory + "/subdir/clock.txt");
    sync.updateTime(42);
    EXPECT_EQ(contents(directory + "/outside"), "unchanged\n");
}

TEST_F(TestTimeSyncPathTest, RejectsHardLinkBeforeTruncation) {
    ASSERT_EQ(link((directory + "/outside").c_str(),
        (directory + "/subdir/clock.txt").c_str()), 0);
    TestTimeSync sync(directory + "/subdir/clock.txt");
    sync.updateTime(42);
    EXPECT_EQ(contents(directory + "/outside"), "unchanged\n");
}

TEST_F(TestTimeSyncPathTest, RejectsFifoWithoutBlocking) {
    ASSERT_EQ(mkfifo((directory + "/subdir/clock.txt").c_str(), 0600), 0);
    TestTimeSync sync(directory + "/subdir/clock.txt");
    sync.updateTime(42);
    struct stat st;
    ASSERT_EQ(lstat((directory + "/subdir/clock.txt").c_str(), &st), 0);
    EXPECT_TRUE(S_ISFIFO(st.st_mode));
}

TEST(TimerFactoryMockTest, CreateRdkDefaultTimeSync) {
    ITimeSync* sync = createTimeSync("rdkdefault", "");
    ASSERT_CAST_AND_DELETE(sync, RdkDefaultTimeSync);
}

/*#ifdef TEE_ENABLED
TEST(TimerFactoryMockTest, CreateTeeTimeSync) {
    ITimeSync* sync = createTimeSync("tee", "");
    ASSERT_CAST_AND_DELETE(sync, TeeTimeSync);
}
#endif*/

TEST(TimerFactoryMockTest, CreateInvalidTimeSync) {
    ITimeSync* sync = createTimeSync("blah", "");
    ASSERT_EQ(sync, nullptr);
}
int main(int argc, char* argv[]){
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
