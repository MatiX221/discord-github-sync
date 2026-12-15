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

}  // namespace

int main() {
  test_image_segments();
  test_reply_quote_formatting();
  std::cout << "test_markdown_translator: ALL PASSED\n";
  return 0;
}
