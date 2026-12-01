// Copyright 2026 Proyectos y Sistemas de Mantenimiento SL (eProsima).
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/*
 * GHSA-5frv-ph8w-rmp9: TCP frames start with a 2-byte length chosen by the peer (up to 65535).
 * The transport must never read a frame into its input buffer (512 bytes by default) when it doesn't fit.
 *
 * The platform layer is replaced by a fake socket that replays what the Agent sent, segment by segment.
 */

extern "C"
{
#include <c/profile/transport/ip/tcp/tcp_transport.c>
#include <c/util/time.c>
}

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <deque>
#include <iterator>
#include <vector>

static uxrTCPTransport transport;
static std::deque<std::vector<uint8_t>> incoming;   // TCP segments sent by the Agent, not read yet
static bool disconnected;

extern "C"
{
bool uxr_init_tcp_platform(
        struct uxrTCPPlatform* /* platform */,
        uxrIpProtocol /* ip_protocol */,
        const char* /* ip */,
        const char* /* port */)
{
    return true;
}

bool uxr_close_tcp_platform(
        struct uxrTCPPlatform* /* platform */)
{
    return true;
}

size_t uxr_write_tcp_data_platform(
        struct uxrTCPPlatform* /* platform */,
        const uint8_t* /* buf */,
        size_t len,
        uint8_t* errcode)
{
    *errcode = 0;
    return len;
}

/*
 * Like recv(): copies up to `len` bytes of the next segment into `buf`.
 * A real recv() may write all `len` bytes, so asking for more than the input buffer has left is the overflow.
 */
size_t uxr_read_tcp_data_platform(
        struct uxrTCPPlatform* /* platform */,
        uint8_t* buf,
        size_t len,
        int /* timeout */,
        uint8_t* errcode)
{
    *errcode = 0;

    uint8_t* const buffer_end = std::end(transport.input_buffer.buffer);
    const bool into_input_buffer = (transport.input_buffer.buffer <= buf) && (buf <= buffer_end);
    if (into_input_buffer && (len > static_cast<size_t>(buffer_end - buf)))
    {
        ADD_FAILURE() << "asked to read " << len << " bytes with " << (buffer_end - buf) << " left in the input buffer";
        incoming.clear();
        return 0;
    }

    if (incoming.empty())
    {
        return 0;
    }

    std::vector<uint8_t>& segment = incoming.front();
    const size_t count = (std::min)(len, segment.size());   // parenthesized: <windows.h> defines a min() macro
    std::copy_n(segment.begin(), count, buf);
    segment.erase(segment.begin(), segment.begin() + static_cast<std::ptrdiff_t>(count));
    if (segment.empty())
    {
        incoming.pop_front();
    }
    return count;
}

void uxr_disconnect_tcp_platform(
        struct uxrTCPPlatform* /* platform */)
{
    disconnected = true;
    incoming.clear();   // the connection is closed: nothing else arrives
}

}

class TCPTransportTest : public testing::Test
{
protected:

    TCPTransportTest()
    {
        incoming.clear();
        disconnected = false;
        error_code = 0;     // file-scope in tcp_transport.c: don't let one test's error leak into the next
        uxr_init_tcp_transport(&transport, UXR_IPv4, "127.0.0.1", "2018");
    }

    /*
     * Receives as the session does, one call at a time, until a message is complete or nothing is left.
     */
    bool receive(
            size_t& length)
    {
        uint8_t* message = nullptr;
        do
        {
            if (transport.comm.recv_msg(transport.comm.instance, &message, &length, 0))
            {
                return true;
            }
        }
        while (!incoming.empty());
        return false;
    }

    static const size_t buffer_size = sizeof(transport.input_buffer.buffer);   // 512 by default
};

const size_t TCPTransportTest::buffer_size;

/*
 * A frame as the advisory's PoC Agent sends it: 2-byte little-endian length, then `length` bytes of 'A'.
 */
static std::vector<uint8_t> frame(
        size_t length)
{
    std::vector<uint8_t> bytes = {static_cast<uint8_t>(length), static_cast<uint8_t>(length >> 8)};
    bytes.insert(bytes.end(), length, 'A');
    return bytes;
}

/*
 * The advisory's "600" case: a 600-byte frame in a single segment.
 */
TEST_F(TCPTransportTest, OversizedFrameIsRejected)
{
    incoming = {frame(buffer_size + 88)};

    size_t length = 0;
    EXPECT_FALSE(receive(length));
    EXPECT_TRUE(disconnected);
    EXPECT_NE(0, transport.comm.comm_error());
}

/*
 * The smallest frame that doesn't fit: one byte more than the input buffer.
 */
TEST_F(TCPTransportTest, FrameOneByteTooBigIsRejected)
{
    incoming = {frame(buffer_size + 1)};

    size_t length = 0;
    EXPECT_FALSE(receive(length));
    EXPECT_TRUE(disconnected);
    EXPECT_NE(0, transport.comm.comm_error());
}

/*
 * The advisory's "600 split" case: the length arrives one byte at a time and the payload in two segments,
 * 256 + 344 bytes.
 */
TEST_F(TCPTransportTest, OversizedSplitFrameIsRejected)
{
    std::vector<uint8_t> bytes = frame(buffer_size + 88);
    incoming = {
        {bytes[0]},
        {bytes[1]},
        {bytes.begin() + 2, bytes.begin() + 2 + 256},
        {bytes.begin() + 2 + 256, bytes.end()}
    };

    size_t length = 0;
    EXPECT_FALSE(receive(length));
    EXPECT_TRUE(disconnected);
    EXPECT_NE(0, transport.comm.comm_error());
}

/*
 * Guard, the advisory's "512" boundary case: a frame that exactly fills the input buffer is still received.
 */
TEST_F(TCPTransportTest, FrameThatFillsTheBufferIsReceived)
{
    incoming = {frame(buffer_size)};

    size_t length = 0;
    EXPECT_TRUE(receive(length));
    EXPECT_EQ(buffer_size, length);
    EXPECT_FALSE(disconnected);
    EXPECT_EQ(0, transport.comm.comm_error());
}
