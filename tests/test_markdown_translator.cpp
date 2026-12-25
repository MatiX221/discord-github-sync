#include <cassert>
#include <iostream>
#include <string>

#include "sync/MarkdownTranslator.hpp"

namespace {

void test_image_segments() {
  const syncbot::GitHubToDiscordContext ctx{"MatiX221/gh-sync-test"};

  const std::string img_before_text =
      R"(<img width="1056" height="2534" alt="partner-675342569" src="https://github.com/user-attachments/assets/a29fc9f9-1b60-43aa-a1f9-7776906a4326" />)"
      "\nHello from GitHub!";

  const std::string flat = syncbot::MarkdownTranslator::github_to_discord(img_before_text, ctx);
  assert(flat.find("<img") == std::string::npos);
  assert(flat.find(
             "https://github.com/user-attachments/assets/a29fc9f9-1b60-43aa-a1f9-7776906a4326") !=
         std::string::npos);
  assert(flat.find("Hello from GitHub!") != std::string::npos);

  const auto segs1 =
      syncbot::MarkdownTranslator::split_github_to_discord_segments(img_before_text, ctx);
  assert(segs1.size() == 2);
  assert(segs1[0].text.empty());
  assert(segs1[0].image_url ==
         "https://github.com/user-attachments/assets/a29fc9f9-1b60-43aa-a1f9-7776906a4326");
  assert(segs1[1].text == "Hello from GitHub!");
  assert(segs1[1].image_url.empty());

  const std::string text_before_img =
      "Check this:\n![shot](https://github.com/user-attachments/assets/abc123)";
  const auto segs2 =
      syncbot::MarkdownTranslator::split_github_to_discord_segments(text_before_img, ctx);
  assert(segs2.size() == 1);
  assert(segs2[0].text == "Check this:");
  assert(segs2[0].image_url == "https://github.com/user-attachments/assets/abc123");

  const std::string code_img = "```html\n<img src=\"https://example.com/a.png\" />\n```";
  const auto segs3 = syncbot::MarkdownTranslator::split_github_to_discord_segments(code_img, ctx);
  assert(segs3.size() == 1);
  assert(segs3[0].image_url.empty());
  assert(segs3[0].text.find("<img src=\"https://example.com/a.png\" />") != std::string::npos);
}

void test_reply_quote_formatting() {
  assert(syncbot::MarkdownTranslator::format_reply_quote("alice", "Hello world") ==
         "> **alice** wrote:\n> Hello world");

  assert(syncbot::MarkdownTranslator::format_reply_quote("bob", "Line 1\r\n\r\nLine 2") ==
         "> **bob** wrote:\n> Line 1\n>\n> Line 2");

  assert(syncbot::MarkdownTranslator::format_reply_quote(
             "carol", "**carol** on GitHub:\nActual comment text") ==
         "> **carol** wrote:\n> Actual comment text");

  const std::string utf8_msg = "Zażółć gęślą jaźń 1234567890";
  assert(syncbot::MarkdownTranslator::format_reply_quote("dave", utf8_msg, 11) ==
         "> **dave** wrote:\n> Zażółć...");
  assert(syncbot::MarkdownTranslator::format_reply_quote("dave", utf8_msg, 9) ==
         "> **dave** wrote:\n> Zażół...");

  const std::string many_lines = "L1\nL2\nL3\nL4\nL5";
  assert(syncbot::MarkdownTranslator::format_reply_quote("eve", many_lines) ==
         "> **eve** wrote:\n> L1\n> L2\n> L3\n> L4...");

  assert(syncbot::MarkdownTranslator::format_reply_quote("alice", "   \n\t  ").empty());
}

void test_components_v2_chunking() {
  using syncbot::ComponentsV2PackOptions;
  using syncbot::GitHubToDiscordContext;
  using syncbot::MarkdownTranslator;
  const GitHubToDiscordContext ctx{"MatiX221/gh-sync-test"};

  // 1. img -> text stays in 1 message in exact order
  const std::string img_then_text = "![img](https://example.com/1.png)\nHello after image!";
  const auto m1 = MarkdownTranslator::split_github_to_discord_components(img_then_text, ctx);
  assert(m1.size() == 1);
  assert(m1[0].blocks.size() == 2);
  assert(m1[0].blocks[0].is_media_gallery);
  assert(m1[0].blocks[0].image_urls.size() == 1);
  assert(!m1[0].blocks[1].is_media_gallery);
  assert(m1[0].blocks[1].text == "Hello after image!");

  // 2. text -> img -> text -> img -> text stays in 1 message with 5 blocks in exact order
  const std::string interleaved =
      "A\n![1](https://example.com/1.png)\nB\n![2](https://example.com/2.png)\nC";
  const auto m2 = MarkdownTranslator::split_github_to_discord_components(interleaved, ctx);
  assert(m2.size() == 1);
  assert(m2[0].blocks.size() == 5);
  assert(!m2[0].blocks[0].is_media_gallery && m2[0].blocks[0].text == "A");
  assert(m2[0].blocks[1].is_media_gallery && m2[0].blocks[1].image_urls.size() == 1);
  assert(!m2[0].blocks[2].is_media_gallery && m2[0].blocks[2].text == "B");
  assert(m2[0].blocks[3].is_media_gallery && m2[0].blocks[3].image_urls.size() == 1);
  assert(!m2[0].blocks[4].is_media_gallery && m2[0].blocks[4].text == "C");

  // 3. Consecutive images merge into 1 Media Gallery, splitting after 10 items
  std::string twelve_imgs;
  for (int i = 0; i < 12; ++i) {
    twelve_imgs += "![i](https://example.com/" + std::to_string(i) + ".png)\n";
  }
  const auto m3 = MarkdownTranslator::split_github_to_discord_components(twelve_imgs, ctx);
  assert(m3.size() == 1);
  assert(m3[0].blocks.size() == 2);
  assert(m3[0].blocks[0].is_media_gallery && m3[0].blocks[0].image_urls.size() == 10);
  assert(m3[0].blocks[1].is_media_gallery && m3[0].blocks[1].image_urls.size() == 2);

  // 4. User scenario: text1 -> img1 -> long text2 (>4k) -> img2 -> text3
  std::string long_mid;
  while (long_mid.size() < 4300) {
    long_mid += "Sentence line number for testing splitting cleanly.\n";
  }
  const std::string user_case = "Intro text\n![1](https://example.com/1.png)\n" + long_mid +
                                "\n![2](https://example.com/2.png)\nOutro text";
  const auto m4 = MarkdownTranslator::split_github_to_discord_components(user_case, ctx);
  assert(m4.size() == 2);
  assert(m4[0].total_text_chars() <= MarkdownTranslator::kDefaultComponentsV2CharLimit);
  assert(m4[1].total_text_chars() <= MarkdownTranslator::kDefaultComponentsV2CharLimit -
                                         MarkdownTranslator::kDefaultTailCharHeadroom);
  assert(m4[0].blocks.size() >= 3);
  assert(!m4[0].blocks[0].is_media_gallery);
  assert(m4[0].blocks[1].is_media_gallery);
  assert(!m4[0].blocks[2].is_media_gallery);
  assert(m4[1].blocks.size() == 3);
  assert(!m4[1].blocks[0].is_media_gallery);
  assert(m4[1].blocks[1].is_media_gallery);
  assert(!m4[1].blocks[2].is_media_gallery && m4[1].blocks[2].text == "Outro text");

  // 5. Tail headroom on initial send (3,700 chars splits into 2; 7,800 splits into 3)
  const std::string text_3700(3700, 'a');
  const auto m5 = MarkdownTranslator::split_github_to_discord_components(text_3700, ctx);
  assert(m5.size() == 2);
  assert(m5[0].total_text_chars() <= 3950);
  assert(m5[1].total_text_chars() <= 3450);

  const std::string text_7800(7800, 'b');
  const auto m6 = MarkdownTranslator::split_github_to_discord_components(text_7800, ctx);
  assert(m6.size() == 3);
  for (const auto& msg : m6) {
    assert(msg.total_text_chars() <= 3950);
  }
  assert(m6.back().total_text_chars() <= 3450);

  // 6. Component headroom on initial send (38 components -> splits so last <= 35)
  std::string comps_38;
  for (int i = 0; i < 19; ++i) {
    comps_38 +=
        "T" + std::to_string(i) + "\n![i](https://example.com/" + std::to_string(i) + ".png)\n";
  }
  const auto m7 = MarkdownTranslator::split_github_to_discord_components(comps_38, ctx);
  assert(m7.size() == 2);
  assert(m7[0].blocks.size() <= 40);
  assert(m7[1].blocks.size() <= 35);

  // 7. Edit reconciliation rules
  const std::string text_7550(7550, 'c');  // 3950 + 3600 (tight=2, headroom=3)
  const auto e1 = MarkdownTranslator::reconcile_components_for_edit(text_7550, 2, ctx, {}, {}, 0);
  assert(e1.size() == 2);  // Must NOT spawn a 3rd message just for headroom

  const auto e2 = MarkdownTranslator::reconcile_components_for_edit(text_3700, 2, ctx, {}, {}, 0);
  assert(e2.size() == 2);  // Must NOT collapse 2 -> 1 and violate 500-char headroom

  const std::string text_1000(1000, 'd');
  const auto e3 = MarkdownTranslator::reconcile_components_for_edit(text_1000, 2, ctx, {}, {}, 0);
  assert(e3.size() == 1);  // Cleanly collapses when plenty of headroom remains

  // Persistent anchors across 2 -> 4 -> 6 edits
  std::string big_text_6(18500, 'e');
  const auto e4 = MarkdownTranslator::reconcile_components_for_edit(
      big_text_6, 4, ctx, ComponentsV2PackOptions{}, {2}, 120);
  assert(e4.size() >= 5);
  assert(e4[2].total_text_chars() <= 3950 - 120);
  assert(e4[4].total_text_chars() <= 3950 - 120);

  // 8. Whole fenced code block kept intact when it fits in a fresh message
  const std::string short_lead(3500, 'x');
  const std::string code_block = "```cpp\n" + std::string(1000, 'y') + "\n```";
  const auto m8 =
      MarkdownTranslator::split_github_to_discord_components(short_lead + "\n" + code_block, ctx);
  assert(m8.size() == 2);
  assert(m8[0].blocks[0].text.find("```cpp") == std::string::npos);
  assert(m8[1].blocks[0].text.find("```cpp") == 0);
  assert(m8[1].blocks[0].text.rfind("```") == m8[1].blocks[0].text.size() - 3);

  // 9. Oversized fenced code block (> 3,950) closes and reopens cleanly
  const std::string huge_code = "```py\n" + std::string(4500, 'z') + "\n```";
  const auto m9 = MarkdownTranslator::split_github_to_discord_components(huge_code, ctx);
  assert(m9.size() == 2);
  assert(m9[0].blocks[0].text.rfind("```") == m9[0].blocks[0].text.size() - 3);
  assert(m9[1].blocks[0].text.find("```py\n") == 0);

  // 10. UTF-8 multi-byte characters are never split mid-codepoint
  std::string utf8_big;
  while (utf8_big.size() < 4200) {
    utf8_big += "Zażółć";
  }
  const auto m10 = MarkdownTranslator::split_github_to_discord_components(utf8_big, ctx);
  assert(m10.size() == 2);
  const std::string& p0 = m10[0].blocks[0].text;
  assert(!p0.empty());
  const unsigned char last_byte = static_cast<unsigned char>(p0.back());
  // Valid ending bytes for "Zażółć" are ASCII or continuation byte whose sequence is complete.
  // Verify the first byte of m10[1] is NOT a UTF-8 continuation byte (0b10xxxxxx).
  const unsigned char first_next = static_cast<unsigned char>(m10[1].blocks[0].text.front());
  assert((first_next & 0xC0) != 0x80);
  (void)last_byte;

  // 11. Empty input & helpers
  const auto m_empty = MarkdownTranslator::split_github_to_discord_components("   \n  ", ctx);
  assert(m_empty.size() == 1);
  assert(m_empty[0].blocks.size() == 1);
  assert(m_empty[0].blocks[0].text == "*Empty comment.*");
  assert(m2[0].flatten_to_plain_text().find("https://example.com/1.png") != std::string::npos);
  assert(m2[0].canonical_fingerprint_input() == m2[0].canonical_fingerprint_input());
}

}  // namespace

int main() {
  test_image_segments();
  test_reply_quote_formatting();
  test_components_v2_chunking();
  std::cout << "test_markdown_translator: ALL PASSED\n";
  return 0;
}
