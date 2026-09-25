#include "llama.h"
#include "ggml.h"
#include <iostream>
#include <vector>
#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

int main(int argc, char** argv) {
#ifdef _WIN32
    // Ensure UTF-8 output on Windows terminal/pipes
    SetConsoleOutputCP(CP_UTF8);
#endif

    if (argc < 2) {
        std::cerr << "Usage: ai_translator.exe \"<Text to translate>\"\n";
        return 1;
    }

    std::string user_input = argv[1];

    // Suppress verbose logging from ggml and llama
    ggml_log_set([](ggml_log_level, const char*, void*) {}, nullptr);
    llama_log_set([](ggml_log_level, const char*, void*) {}, nullptr);

    llama_backend_init();

    llama_model_params model_params = llama_model_default_params();
    llama_model* model = llama_model_load_from_file("Qwen2.5-0.5B-Instruct-IQ3_M.gguf", model_params);
    if (!model) {
        std::cerr << "Error: Model file not found in directory.\n";
        return 1;
    }

    const char* tmpl = llama_model_chat_template(model, nullptr);
    std::string user_msg = "Rewrite this in simple, easy-to-understand English. Keep it concise:\n\"" + user_input + "\"";
    std::vector<llama_chat_message> chat_msgs = {
        {"system", "You are a helpful reading assistant. Your job is to simplify difficult or complex sentences into plain, clear English. Output only the simplified version."},
        {"user", user_msg.c_str()}
    };
    std::vector<char> formatted(2048);
    int prompt_len = llama_chat_apply_template(tmpl, chat_msgs.data(), chat_msgs.size(), true, formatted.data(), formatted.size());
    if (prompt_len > (int)formatted.size()) {
        formatted.resize(prompt_len + 1);
        prompt_len = llama_chat_apply_template(tmpl, chat_msgs.data(), chat_msgs.size(), true, formatted.data(), formatted.size());
    }
    std::string prompt(formatted.data(), prompt_len);

    // NEW API UPDATE: Vocab is now separated from Model
    const llama_vocab* vocab = llama_model_get_vocab(model);

    llama_context_params ctx_params = llama_context_default_params();
    ctx_params.n_ctx = 1024; // Scaled to comfortably handle 1,000+ characters with low RAM footprint (~16MB KV cache)
    
    // NEW API UPDATE: llama_init_from_model instead of llama_new_context_with_model
    llama_context* ctx = llama_init_from_model(model, ctx_params);

    std::vector<llama_token> tokens(prompt.length() + 8);
    
    // Pass add_special=false, parse_special=true so ChatML tokens are parsed properly
    int n_tokens = llama_tokenize(vocab, prompt.c_str(), prompt.length(), tokens.data(), tokens.size(), false, true);
    if (n_tokens < 0) {
        tokens.resize(-n_tokens);
        n_tokens = llama_tokenize(vocab, prompt.c_str(), prompt.length(), tokens.data(), tokens.size(), false, true);
    } else {
        tokens.resize(n_tokens);
    }
    std::cout << "PROMPT: [" << prompt << "]\n";
    std::cout << "TOKENS: ";
    for (auto t : tokens) std::cout << t << " ";
    std::cout << "\n";

    llama_sampler* sampler = llama_sampler_chain_init(llama_sampler_chain_default_params());
    llama_sampler_chain_add(sampler, llama_sampler_init_penalties(llama_vocab_n_tokens(vocab), 64, 1.3f, 0.0f, 0.0f));
    llama_sampler_chain_add(sampler, llama_sampler_init_greedy());

    llama_batch batch = llama_batch_get_one(tokens.data(), tokens.size());

    bool has_printed = false;
    llama_token new_token_id = LLAMA_TOKEN_NULL;
    for (int i = 0; i < 220; i++) {
        if (llama_decode(ctx, batch) != 0) break;

        new_token_id = llama_sampler_sample(sampler, ctx, -1);
        
        if (llama_vocab_is_eog(vocab, new_token_id)) break;

        char buf[128];
        int n_chars = llama_token_to_piece(vocab, new_token_id, buf, sizeof(buf), 0, true);
        if (n_chars >= 0) {
            std::string piece(buf, n_chars);
            if (piece.find("<|im_end|>") != std::string::npos || piece.find("<|endoftext|>") != std::string::npos) {
                break;
            }
            if (has_printed && piece.find('\n') != std::string::npos) {
                break;
            }
            if (!piece.empty() && piece != " ") {
                has_printed = true;
            }
            std::cout << piece;
            std::cout.flush();
        }

        // Prepare the next token (positions are tracked automatically by llama_decode)
        batch = llama_batch_get_one(&new_token_id, 1);
    }
    std::cout << std::endl;

    llama_sampler_free(sampler);
    llama_free(ctx);
    
    // NEW API UPDATE: llama_model_free instead of llama_free_model
    llama_model_free(model);
    llama_backend_free();
    return 0;
}