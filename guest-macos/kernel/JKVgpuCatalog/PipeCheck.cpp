#include "Pipe.hpp"
#include "DeviceControl.hpp"
#include "BootOwner.hpp"
#include "DisplayOutput.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <vector>

static uint32_t bits(float value) {
    uint32_t word;
    std::memcpy(&word, &value, sizeof(word));
    return word;
}

static void gammaCheck(uint32_t size) {
    using S = JKPipeState::Status;
    using D = JKPostGamma::Decode;
    JKPipeState pipe;
    uint8_t submit[kRgfxPipeTransactionBytes]{};
    JKPipeState::Description info{};
    auto begin = [&]() {
        const auto n = pipe.begin();
        std::memcpy(submit + 0x10, &n, sizeof(n));
        return n;
    };
    auto table = [](uint32_t tx, uint32_t count) {
        std::vector<uint32_t> words(6 + 4*count, 0u);
        words[0] = tx;
        words[2] = count;
        words[5] = bits(1.0f);
        for (unsigned i = 0; i < count; ++i) {
            float f = count <= 1 ? 0 : static_cast<float>(i)/(count-1);
            words[6+4*i] = words[7+4*i] = words[8+4*i] = bits(f);
        }
        return words;
    };
    auto stage = [&](const std::vector<uint32_t> &data, unsigned selector=7) {
        return pipe.stage(reinterpret_cast<const uint8_t *>(data.data()),data.size()*4,selector);
    };
    for (unsigned count : {0u, 2u, 255u, 256u, 1024u, kRgfxGammaMaxEntries}) {
        const auto tx = begin();
        assert(stage(table(tx, count)) == D::Stage);
        assert(stage(table(tx+1, 9)) == D::Ignored);
        assert(pipe.post.count == count && pipe.post.identity);
        for (const auto &channel : pipe.post.values)
            for (unsigned i = 0; i < JKPostGamma::samples; ++i)
                assert(channel[i] == i * 257);
        assert(pipe.submit(submit,size,info)==S::ApplyGamma && info.flags==JKPipeState::Gamma);
        assert(pipe.wait(tx)==S::NotReady);
        assert(pipe.applied(true)==S::Complete && pipe.wait(tx)==S::Complete);
        assert(pipe.applied(true)==S::Invalid);
        assert(pipe.submit(submit,size,info)==S::Invalid);
    }
    const auto tx = begin();
    auto data = table(tx,3);
    data[10] = bits(0.25f);
    data[11] = bits(0.5f);
    data[12] = bits(0.75f);
    assert(stage(data)==D::Stage && !pipe.post.identity);
    assert(pipe.post.values[0][128] < pipe.post.values[1][128] &&
           pipe.post.values[1][128] < pipe.post.values[2][128]);
    assert(pipe.submit(submit,size,info)==S::ApplyGamma);
    assert(pipe.applied(false)==S::Unsupported && pipe.wait(tx)==S::NotReady);
    assert(pipe.wait(tx-1)==S::Complete);
    for (unsigned n : {0u, 2u, 256u, 1024u}) {
        const auto keep = begin();
        assert(stage(table(keep,n))==D::Stage);
        assert(pipe.post.unchanged(true) && !pipe.post.unchanged(false));
        assert(!pipe.post.maxError && !pipe.post.different);
        assert(pipe.submit(submit,size,info)==S::ApplyGamma);
        assert(pipe.unchanged()==S::Complete && pipe.wait(keep)==S::Complete);
        assert(pipe.unchanged()==S::Invalid);
    }
    assert(JKPostGamma::linear(bits(0.5f)+2,1,2));
    assert(!JKPostGamma::linear(bits(0.5f)+3,1,2));
    assert(!JKPostGamma::linear(bits(1.0f)-1,2,2));
    assert(!JKPostGamma::linear(1,0,2));
    assert(!JKPostGamma::linear(0x7f800000u,1,2));
    for (unsigned n : {3u, 255u, 256u, 1024u, kRgfxGammaMaxEntries}) {
        for (unsigned i = 0; i < n; ++i)
            assert(JKPostGamma::linear(bits(static_cast<float>(i)/(n-1)),i,n-1));
    }
    auto rounded=table(begin(),1024);
    for (unsigned c=0; c<3; ++c)
        rounded[6+4*544+c]=bits(544.0f*(1.0f/1023.0f));
    assert(stage(rounded)==D::Stage && pipe.post.unchanged(true));
    assert(pipe.post.different==3 && pipe.post.maxError==1);
    auto subtle=table(begin(),1024);
    for (unsigned c=0; c<3; ++c)
        subtle[14+c]=bits(2.0f/1023.0f+0.000001f);
    assert(stage(subtle)==D::Stage && pipe.post.identity && !pipe.post.different);
    assert(!pipe.post.unchanged(true));
    auto tinted=table(begin(),1024);
    ++tinted[14];
    assert(stage(tinted)==D::Stage && pipe.post.identity && !pipe.post.unchanged(true));
    // 即使 256 个输出采样点没有变化，原始 1024 项中其他点发生变化也不能跳过。
    auto narrow=table(begin(),1024);
    narrow[14]=bits(0.6f);
    assert(stage(narrow)==D::Stage && pipe.post.identity && !pipe.post.sourceLinear);
    assert(pipe.post.different == 1 && pipe.post.maxError == 39321 - 128);
    assert(!pipe.post.unchanged(true));
    assert(pipe.submit(submit,size,info)==S::ApplyGamma && pipe.unchanged()==S::Invalid);
    assert(pipe.applied(false)==S::Unsupported);
    auto wrong=table(begin(),2);
    wrong[2] = kRgfxGammaMaxEntries+1;
    assert(stage(wrong)==D::Invalid && pipe.submit(submit,size,info)==S::Unsupported);
    auto truncated=table(begin(),3);
    truncated.pop_back();
    assert(stage(truncated)==D::Invalid && pipe.submit(submit,size,info)==S::Unsupported);
    for (uint32_t f : {0x7fc00000u,0x7f800000u,0xbf800000u,0x3f800001u}) {
        auto invalid=table(begin(),1024);
        invalid[10]=f;
        assert(stage(invalid)==D::Unsupported);
        assert(pipe.submit(submit,size,info)==S::Unsupported);
    }
    for (unsigned selector : {5u,6u}) {
        assert(stage(table(begin(),4),selector)==D::Unsupported);
        assert(pipe.submit(submit,size,info)==S::Unsupported);
    }
    assert(stage(table(begin(),256))==D::Stage);
    submit[0x18]=submit[0x20]=1;
    assert(pipe.submit(submit,size,info)==S::Unsupported && (info.flags & JKPipeState::Image));
    assert(pipe.applied(true)==S::Invalid);
    std::memset(submit, 0, sizeof(submit));
    const uint64_t cookie = 0x1234567812345678ull;
    std::memcpy(submit+0x100, &cookie, sizeof(cookie));
    const auto missing = begin();
    assert(pipe.submit(submit,size,info)==S::Unsupported && !info.id && !info.cookie);
    assert(pipe.wait(missing)==S::NotReady);
    const auto empty = begin();
    assert(pipe.submit(submit,size,info,true)==S::Complete && info.flags==JKPipeState::Notify);
    assert(info.id==empty && info.cookie==cookie && pipe.wait(empty)==S::Complete);
    const auto words = rgfxPipeCompletionCount(size,true);
    assert(words==(size==264 ? 8u : 11u));
    uint64_t message[kRgfxPipeCompletionWordsMax]{};
    rgfxPipeCompletionWords(message,words,info.cookie,info.id,31337);
    assert(message[0]==cookie && message[1]==(uint64_t(empty)<<32) && message[3]==31337);
    assert(message[8]==(size==264 ? 0u : 1u));
    assert(pipe.submit(submit,size,info,true)==S::Invalid && !info.id && !info.cookie);
    const auto keep = begin();
    assert(stage(table(keep,256))==D::Stage);
    assert(pipe.submit(submit,size,info,true)==S::ApplyGamma && info.id==keep && info.cookie==cookie);
    assert(pipe.wait(keep)==S::NotReady && pipe.unchanged()==S::Complete && pipe.wait(keep)==S::Complete);
    const auto failed = begin();
    assert(stage(table(failed,256))==D::Stage);
    assert(pipe.submit(submit,size,info,true)==S::ApplyGamma && pipe.applied(false)==S::Unsupported);
    assert(pipe.wait(failed)==S::NotReady);
    const auto image = begin();
    submit[0x18]=submit[0x20]=1;
    assert(pipe.submit(submit,size,info,true)==S::Unsupported && !info.id && !info.cookie);
    assert(pipe.wait(image)==S::NotReady);
    uint16_t out;
    for (unsigned i=0;i<=65535;++i)
        assert(JKPostGamma::unorm16(bits(static_cast<float>(i)/65535),out) && out==i);
    assert(JKPostGamma::unorm16(bits(0.5f),out) && out==32768);
}

int main() {
    JKDisplayOutput output{};
    uint32_t samples[1024][4]{};
    for (unsigned i = 0; i < 1024; ++i)
        samples[i][0] = samples[i][1] = samples[i][2] = bits(i * (1.0f / 1023));
    assert(!output.size() && !output.flushed(12, 2059, 1372, 8192));
    assert(output.commit(42,12,8,samples,sizeof(samples)) && !output.size());
    assert(!output.flushed(9,2059,1372,8448));
    assert(output.flushed(12,2059,1372,8448));
    assert(output.size()==16432 && output.header.generation==1 && output.header.transaction==8);
    assert(!output.commit(42,9,1,samples,sizeof(samples)) && output.size());
    assert(!output.commit(42,12,9,samples,sizeof(samples)-1) && !output.size());
    samples[10][2]++;
    assert(!output.commit(42,12,9,samples,sizeof(samples)) && !output.size());
    --samples[10][2];
    assert(output.commit(42,12,10,samples,sizeof(samples)) && output.header.generation==2);
    output.reset();
    assert(!output.size() && !output.header.owner && !output.header.flushes);
    assert(output.flushed(9,1920,1080,7680) && !output.size());
    assert(output.commit(42,9,1,samples,sizeof(samples)) && output.header.generation==3);
    std::puts("JK_OUTPUT paired=1 reset=1 bounds=1");
    JKBootOwner boot{};
    assert(!boot.info(501) && !boot.open(501));
    for (uint64_t uid : {0ull, 88ull, 500ull, 0x80000000ull, 0x1000001f5ull})
        assert(!boot.assign(uid));
    assert(boot.assign(501) && !boot.assign(502));
    assert(!boot.info(501) && !boot.open(502));
    assert(boot.open(501) && !boot.open(501) && boot.info(501) && !boot.info(502));
    boot.retire();
    assert(!boot.info(501) && !boot.open(501) && !boot.assign(501));
    JKBootOwner unused{};
    unused.retire();
    assert(!unused.assign(501));
    std::puts("JK_BOOT owner=1 window=1 retired=1");
    jkControl::Description desc{};
    assert(!jkControl::reply(&desc, sizeof(desc) - 1, jkControl::description));
    assert(!jkControl::reply(nullptr, sizeof(desc), jkControl::description));
    assert(!desc.vendor && jkControl::reply(&desc, sizeof(desc), jkControl::description));
    assert(desc.vendor == 0x15ad && desc.device == 0x0405 && desc.kind == 2);
    uint32_t stream[jkControl::streamBytes/4 + 1]{};
    const auto size = jkControl::streamBytes;
    stream[size/4]=0xabcd;
    assert(!jkControl::stream(stream, size-4, 1000, 500));
    assert(!jkControl::stream(stream, size, 0, 500));
    assert(!jkControl::stream(nullptr, size, 1000, 500));
    assert(jkControl::stream(stream, size, 2059, 1372));
    assert(stream[0x08/4]==1 && stream[0x84/4]==1 && stream[size/4]==0xabcd);
    assert(stream[0x1c/4]==2059 && stream[0x44/4]==2059);
    assert(stream[0x20/4]==1372 && stream[0x54/4]==1372);
    uint32_t data[jkControl::queryBytes/4 + 1]{};
    unsigned accepted=0;
    for (unsigned request=0;request<=65536;++request) {
        const bool ok=jkControl::pipeline(data, jkControl::queryBytes, request, 1280, 720);
        assert(ok==(request && request<65536 && request!=64 && !(request & (request-1))));
        accepted+=ok;
    }
    assert(accepted==15);
    for (auto request:{1u,2u,16u}) {
        std::memset(data,0xa5,sizeof(data));
        data[0]=0;
        data[1]=request;
        assert(!jkControl::pipeline(data,jkControl::queryBytes-1,request,1280,720));
        assert(jkControl::pipeline(data,jkControl::queryBytes,request,1280,720));
        assert(data[0]==0 && data[1]==request && data[2]==1);
        assert(data[jkControl::queryBytes/4]==0xa5a5a5a5u);
        if (request==1)
            assert(data[3]==5 && data[7]==8 && data[12]==0xbf800000);
        if (request==2)
            assert(!data[3] && !data[4] && !data[5]);
        if (request==16)
            assert(data[12]==720 && data[13]==1280);
    }
    std::puts("JK_STREAM size=176 pipeline=6508 selectors=15");
    const uint64_t fb = 0x100000483ull;
    const auto control = rgfxAgdcDisplays(1, 0x100000242ull, &fb);
    assert(control.field_00[0] == 2 && control.field_20[4] == 1);
    assert(control.field_3c[0] == fb && !control.field_3c[1]);
    uint32_t modes[0x196c / 4] = {0, 0x10};
    assert(!jkControl::mode(modes, sizeof(modes) - 1, 1024, 768));
    assert(!jkControl::mode(modes, sizeof(modes), 1024, 0));
    assert(jkControl::mode(modes, sizeof(modes), 1024, 768));
    assert(modes[1] == 0x10 && modes[2] == 1);
    for (auto pos : {10, 10 + 0x188 / 4})
        assert(modes[pos + 2] == 768 && modes[pos + 3] == 1024 && modes[pos + 6] == 0x10000);
    using S = JKPipeState::Status;
    unsigned checked = 0;
    for (uint32_t size : {kRgfxPipeTransactionBytesShort, kRgfxPipeTransactionBytes}) {
        gammaCheck(size);
        JKPipeState pipe;
        JKPipeState::Description meta{};
        uint8_t buffer[kRgfxPipeTransactionBytes]{};
        auto begin = [&] {
            const auto id = pipe.begin();
            std::memcpy(buffer + 0x10, &id, sizeof(id));
            return id;
        };
        auto id = begin();
        assert(pipe.submit(buffer, size-1, meta) == S::Invalid);
        assert(pipe.wait(id) == S::NotReady);
        assert(pipe.submit(buffer, size, meta) == S::Complete && !meta.flags);
        assert(pipe.submit(buffer, size, meta) == S::Invalid && pipe.wait(id) == S::Complete);
        for (unsigned pos = 0; pos < size; ++pos) {
            if (pos >= 0x10 && pos < 0x14)
                continue;
            id = begin();
            buffer[pos] = 1;
            assert(pipe.submit(buffer, size, meta) == S::Unsupported && meta.flags);
            assert(pipe.wait(id) != S::Complete);
            buffer[pos] = 0;
            ++checked;
        }
        begin();
        pipe.refusedColor();
        assert(pipe.submit(buffer, size, meta) == S::Unsupported && meta.flags == JKPipeState::Gamma);
        begin();
        buffer[0x18] = buffer[0x20] = buffer[0x100] = 1;
        buffer[0] = 0x40;
        assert(pipe.submit(buffer, size, meta) == S::Unsupported);
        assert((meta.flags & (JKPipeState::Image | JKPipeState::Matrix | JKPipeState::Notify)) ==
               (JKPipeState::Image | JKPipeState::Matrix | JKPipeState::Notify));
        std::memset(buffer, 0, sizeof(buffer));
        const auto old = begin();
        id = pipe.begin();
        assert(pipe.submit(buffer, size, meta) == S::Invalid && pipe.wait(old) != S::Complete);
        std::memcpy(buffer + 0x10, &id, sizeof(id));
        assert(pipe.submit(buffer, size, meta) == S::Complete && pipe.wait(id) == S::Complete);
    }
    std::printf("JK_PIPE sizes=264,280 declined=%u\n",checked);
    std::puts("JK_GAMMA sizes=264,280 linear=6 unorm16=65536");
    std::puts("JK_COMPLETION sizes=264,280 words=8,11 checked=12");
}
