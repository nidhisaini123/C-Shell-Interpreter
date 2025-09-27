#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <glob.h>
#include <signal.h>
#include <termios.h>
#include <dirent.h>
#include <sys/stat.h>
#include <limits.h>
#include <ctype.h> 

#define PROMPT "MTL458 > "
#define MAX_ARGS   256
#define MAX_TOKENS 512
#define HISTORY_MAX 2048

static char oldpwd[PATH_MAX] = ""; 

// Utilities 
static void die(const char *msg){ 
    perror(msg); 
    exit(EXIT_FAILURE); 
}

static void *xmalloc(size_t n){ 
    void *p = malloc(n); 
    if(!p) die("malloc"); 
    return p; 
}

static char *xstrdup(const char *s){ 
    if(!s) return NULL; 
    char *d = strdup(s); 
    if(!d) die("strdup"); 
    return d; 
}

// Tab Completion
static int find_single_match(const char *path_prefix, char **out_match) {
    if (!path_prefix || !out_match) return 0;
    *out_match = NULL;
    const char *last_slash = strrchr(path_prefix, '/');
    char dirbuf[PATH_MAX];
    const char *base_prefix;

    if (last_slash) {
        size_t dirlen = (size_t)(last_slash - path_prefix);
        if (dirlen == 0) { strcpy(dirbuf, "/"); }
        else {
            if (dirlen >= sizeof(dirbuf)) return 0;
            memcpy(dirbuf, path_prefix, dirlen);
            dirbuf[dirlen] = '\0';
        }
        base_prefix = last_slash + 1;
    } else {
        strcpy(dirbuf, ".");
        base_prefix = path_prefix;
    }

    DIR *d = opendir(dirbuf);
    if (!d) return 0;

    struct dirent *ent;
    int count = 0;
    char *single_match_name = NULL;
    size_t prefix_len = strlen(base_prefix);

    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (strncmp(ent->d_name, base_prefix, prefix_len) == 0) {
            count++;
            if (count == 1) {
                single_match_name = xstrdup(ent->d_name);
            } else {
                free(single_match_name);
                single_match_name = NULL;
                break;
            }
        }
    }
    closedir(d);

    if (count == 1) {
        if (last_slash) {
            size_t dirlen = strlen(dirbuf);
            if(dirlen > 1 && dirbuf[dirlen-1] == '/') dirlen--;
            size_t need = dirlen + 1 + strlen(single_match_name) + 1;
            *out_match = (char*)xmalloc(need);
            snprintf(*out_match, need, "%.*s/%s", (int)dirlen, dirbuf, single_match_name);
            free(single_match_name);
        } else {
            *out_match = single_match_name;
        }
    }
    return count;
}

static ssize_t getline_tab(char **lineptr, size_t *n, FILE *stream) {
    int fd = fileno(stream);
    if (!isatty(fd)) return getline(lineptr, n, stream);

    struct termios saved, raw;
    tcgetattr(fd, &saved);
    raw = saved;
    raw.c_lflag &= ~(ICANON | ECHO);
    tcsetattr(fd, TCSAFLUSH, &raw);

    size_t cap = (*n > 0) ? *n : 256;
    char *buf = *lineptr ? *lineptr : (char*)xmalloc(cap);
    if (!buf) { tcsetattr(fd, TCSAFLUSH, &saved); return -1; }
    size_t len = 0;

    int c;
    while ((c = fgetc(stream)) != EOF) {
        if (c == '\n') {
            putchar('\n');
            break;
        } else if (c == '\t') {
            size_t word_start_pos = len;
            while (word_start_pos > 0 && !isspace((unsigned char)buf[word_start_pos-1])) {
                word_start_pos--;
            }

            char prefix[PATH_MAX];
            size_t prefix_len = len - word_start_pos;
            if (prefix_len >= sizeof(prefix)) continue;
            memcpy(prefix, buf + word_start_pos, prefix_len);
            prefix[prefix_len] = '\0';

            char *match = NULL;
            if (find_single_match(prefix, &match) == 1 && match) {
                const char *suffix = match + strlen(prefix);
                size_t suffix_len = strlen(suffix);

                if (len + suffix_len + 2 >= cap) {
                    while (len + suffix_len + 2 >= cap) cap *= 2;
                    buf = (char*)realloc(buf, cap);
                    if (!buf) { free(match); tcsetattr(fd, TCSAFLUSH, &saved); return -1; }
                }
                
                memcpy(buf + len, suffix, suffix_len);
                len += suffix_len;
                
                fwrite(suffix, 1, suffix_len, stdout);

                struct stat st;
                if (stat(buf, &st) == 0 && S_ISDIR(st.st_mode)) {
                     buf[len++] = '/';
                     putchar('/');
                }

                fflush(stdout);
                free(match);
            }
        } else if (c == 127 || c == 8) { // Backspace
            if (len > 0) {
                len--;
                fputs("\b \b", stdout);
                fflush(stdout);
            }
        } else if (isprint((unsigned char)c)) {
            if (len + 1 >= cap) {
                cap *= 2;
                buf = (char*)realloc(buf, cap);
                if (!buf) { tcsetattr(fd, TCSAFLUSH, &saved); return -1; }
            }
            buf[len++] = (char)c;
            putchar(c);
            fflush(stdout);
        }
    }

    tcsetattr(fd, TCSAFLUSH, &saved);
    buf[len] = '\0';
    *lineptr = buf;
    *n = cap;
    if (c == EOF && len == 0) return -1;
    return (ssize_t)len;
}

// History 
static char *history_buf[HISTORY_MAX];
static size_t history_len = 0;
static void history_add(const char *line){
    if(!line || !*line) return;
    if(history_len > 0 && strcmp(history_buf[history_len-1], line) == 0) return;
    if(history_len < HISTORY_MAX){ history_buf[history_len++] = xstrdup(line); }
    else { free(history_buf[0]); memmove(&history_buf[0], &history_buf[1], sizeof(char*)*(HISTORY_MAX-1)); history_buf[HISTORY_MAX-1] = xstrdup(line); }
}
static int builtin_history(char **argv){
    int n = (int)history_len;
    if(argv[1]){ 
        n = atoi(argv[1]); 
        if(n < 0) n = 0; 
    }
    if(n > (int)history_len) {
        n = (int)history_len;
    }
    int start = (int)history_len - n;
    for(int i = start; i < (int)history_len; i++) {
        printf("%s\n", history_buf[i]);
    }
    return 0;
}

// Tokenizer 
typedef enum { T_WORD, T_PIPE, T_SEMI, T_AND, T_OR, T_IN, T_OUT, T_APPEND } TokType;
typedef struct { TokType type; char *text; } Token;
static bool is_special(char c){ return (c=='|'||c==';'||c=='<'||c=='>'||c=='&'); }
static Token make_token(TokType t, const char *txt){ Token tok; tok.type=t; tok.text=txt?xstrdup(txt):NULL; return tok; }
static void free_tokens(Token *toks, int ntok){ for(int i=0;i<ntok;i++) free(toks[i].text); }
static int tokenize(const char *line, Token *out){
    int ntok=0; const char *p=line;
    while(*p){
        while(isspace((unsigned char)*p)) p++;
        if(!*p) break;
        if(*p=='"' || *p=='\''){
            char quote = *p++;
            size_t cap=64,len=0; char *buf=(char*)xmalloc(cap);
            while(*p && *p!=quote){
                if(*p == '\\' && p[1] == quote) { p++; }
                if(len+1>=cap){ cap*=2; buf=(char*)realloc(buf,cap); if(!buf) die("realloc"); }
                buf[len++] = *p++;
            }
            if (*p != quote) {
                free(buf);
                fprintf(stderr, "Invalid Command\n");
                return -1; 
            }
            p++; 

            buf[len]='\0';
            out[ntok++] = make_token(T_WORD, buf);
            free(buf);
            continue;
        }
        if(is_special(*p)){
            if(p[0]=='&' && p[1]=='&'){ out[ntok++]=make_token(T_AND,NULL); p+=2; continue; }
            if(p[0]=='|' && p[1]=='|'){ out[ntok++]=make_token(T_OR,NULL);  p+=2; continue; }
            if(p[0]=='>' && p[1]=='>'){ out[ntok++]=make_token(T_APPEND,NULL); p+=2; continue; }
            if(*p=='|'){ out[ntok++]=make_token(T_PIPE,NULL); p++; continue; }
            if(*p==';'){ out[ntok++]=make_token(T_SEMI,NULL); p++; continue; }
            if(*p=='<'){ out[ntok++]=make_token(T_IN,NULL); p++; continue; }
            if(*p=='>'){ out[ntok++]=make_token(T_OUT,NULL); p++; continue; }
        }
        const char *start=p; while(*p && !isspace((unsigned char)*p) && !is_special(*p)) p++;
        size_t n = (size_t)(p-start); char *w=(char*)xmalloc(n+1); memcpy(w,start,n); w[n]='\0';
        out[ntok++] = make_token(T_WORD, w);
        free(w);
    }
    return ntok;
}

// Command Structure 
typedef struct { char **argv; char *in_redir; char *out_redir; bool append; bool is_builtin; } Command;
typedef struct { Command left; bool has_pipe; Command right; } Pipeline;
typedef enum { CHAIN_END, CHAIN_SEMI, CHAIN_AND, CHAIN_OR } ChainOp;
static void free_pipeline(Pipeline *p);

// Globbing 
static void free_argv(char **argv){ if(!argv) return; for(int i=0; argv[i]; ++i) free(argv[i]); free(argv); }
static char **expand_glob(char **argv){
    char **outv=(char**)xmalloc(sizeof(char*)*MAX_ARGS); int outc=0;
    for(int i=0; argv[i]; ++i){
        const char *s=argv[i];
        if(strpbrk(s, "*?[]")!=NULL){
            glob_t g; memset(&g,0,sizeof(g));
            if(glob(s,GLOB_NOCHECK,NULL,&g)==0){
                for(size_t k=0;k<g.gl_pathc && outc<MAX_ARGS-1; ++k) {
                    outv[outc++]=xstrdup(g.gl_pathv[k]);
                }
            } else { outv[outc++]=xstrdup(s); }
            globfree(&g);
        } else { outv[outc++]=xstrdup(s); }
        if(outc>=MAX_ARGS-1) break;
    }
    outv[outc]=NULL; return outv;
}

// Parser 
static int build_command_from_tokens(Token *toks, int ntok, int *idx, Command *cmd){
    memset(cmd,0,sizeof(*cmd));
    char *argv_tmp[MAX_ARGS]; int argc=0;
    while(*idx < ntok){
        TokType t = toks[*idx].type;
        if(t==T_PIPE || t==T_SEMI || t==T_AND || t==T_OR) break;
        if(t==T_IN || t==T_OUT || t==T_APPEND){
            TokType rt = t; (*idx)++;
            if(*idx>=ntok || toks[*idx].type!=T_WORD){ fprintf(stderr, "Invalid Command\n"); return -1; }
            char *fname = toks[*idx].text;
            if(rt==T_IN){ free(cmd->in_redir); cmd->in_redir = xstrdup(fname); }
            else { free(cmd->out_redir); cmd->out_redir = xstrdup(fname); cmd->append = (rt==T_APPEND); }
            (*idx)++; continue;
        }
        if(t==T_WORD){ if(argc<MAX_ARGS-1) argv_tmp[argc++] = toks[*idx].text; else { fprintf(stderr,"Invalid Command\n"); return -1; } (*idx)++; continue; }
        (*idx)++;
    }
    if(argc==0){ if (*idx < ntok) return 0; fprintf(stderr,"Invalid Command\n"); return -1; }
    argv_tmp[argc]=NULL;
    char **rawv=(char**)xmalloc(sizeof(char*)*(argc+1)); for(int i=0;i<argc;i++) rawv[i]=xstrdup(argv_tmp[i]); rawv[argc]=NULL;
    cmd->argv = expand_glob(rawv);
    free_argv(rawv);
    cmd->is_builtin=false;
    if(cmd->argv[0] && (strcmp(cmd->argv[0],"cd")==0 || strcmp(cmd->argv[0],"pwd")==0 || strcmp(cmd->argv[0],"history")==0 || strcmp(cmd->argv[0],"exit")==0)) cmd->is_builtin=true;
    return 0;
}
static int parse_pipeline(Token *toks, int ntok, int *idx, Pipeline *pipe){
    memset(pipe,0,sizeof(*pipe));
    if(build_command_from_tokens(toks,ntok,idx,&pipe->left)!=0) return -1;
    if(*idx<ntok && toks[*idx].type==T_PIPE){ pipe->has_pipe=true; (*idx)++; if(build_command_from_tokens(toks,ntok,idx,&pipe->right)!=0) return -1; }
    return 0;
}

// Built-in fns
static int builtin_cd(char **argv){
    char current_dir[PATH_MAX];
    if (getcwd(current_dir, sizeof(current_dir)) == NULL) {
        fprintf(stderr, "Invalid Command\n"); 
        return 1;
    }
    const char *target_path;
    bool print_path_on_success = false;
    if (argv[1] == NULL) {
        target_path = getenv("HOME");
        if (target_path == NULL) {
            fprintf(stderr, "Invalid Command\n");
            return 1;
        }
    } else if (strcmp(argv[1], "-") == 0) {
        if (oldpwd[0] == '\0') {
            fprintf(stderr, "Invalid Command\n"); 
            return 1;
        }
        target_path = oldpwd;
        print_path_on_success = true;
    } else {
        target_path = argv[1];
    }
    char expanded_path[PATH_MAX];
    if (target_path[0] == '~') {
        const char *home_dir = getenv("HOME");
        if (home_dir == NULL) {
            fprintf(stderr, "Invalid Command\n");
            return 1;
        }
        snprintf(expanded_path, sizeof(expanded_path), "%s%s", home_dir, target_path + 1);
    } else {
        strncpy(expanded_path, target_path, sizeof(expanded_path));
        expanded_path[sizeof(expanded_path) - 1] = '\0';
    }

    if (chdir(expanded_path) != 0) {
        fprintf(stderr, "Invalid Command\n");
        return 1;
    }
    strcpy(oldpwd, current_dir);

    if (print_path_on_success) {
        printf("%s\n", expanded_path);
    }
    return 0;
}

static int builtin_pwd(void){
    char buf[4096]; 
    if(!getcwd(buf,sizeof(buf))){ 
        fprintf(stderr, "Invalid Command\n"); 
        return 1; 
    } 
    printf("%s\n", buf); 
    return 0;
}
static int run_builtin(Command *cmd){
    char **argv = cmd->argv;
    if(strcmp(argv[0],"cd")==0) return builtin_cd(argv);
    if(strcmp(argv[0],"pwd")==0) return builtin_pwd();
    if(strcmp(argv[0],"history")==0) return builtin_history(argv);
    if(strcmp(argv[0],"exit")==0) exit(0);
    return 1;
}

// Execution 
static int spawn_with_redirects(char **argv, const char *infile, const char *outfile, bool append){
    pid_t pid=fork();
    if(pid < 0) { fprintf(stderr, "Invalid Command\n"); return 1; }
    if(pid==0){
        if(infile){ int fd=open(infile,O_RDONLY); if(fd<0){ fprintf(stderr,"Invalid Command\n"); _exit(1);} dup2(fd,0); close(fd); }
        if(outfile){ int flags=O_WRONLY|O_CREAT|(append?O_APPEND:O_TRUNC); int fd=open(outfile,flags,0644); if(fd<0){ fprintf(stderr,"Invalid Command\n"); _exit(1);} dup2(fd,1); close(fd); }
        execvp(argv[0],argv);
        fprintf(stderr,"Invalid Command\n"); _exit(127);
    }
    int wstatus; waitpid(pid,&wstatus,0);
    if(WIFEXITED(wstatus)) return WEXITSTATUS(wstatus);
    return 1;
}
static int spawn_pipeline(char **leftv, char **rightv){
    int fds[2]; if(pipe(fds)<0){ fprintf(stderr,"Invalid Command\n"); return 1; }
    pid_t p1=fork(); if(p1==0){ dup2(fds[1],1); close(fds[0]); close(fds[1]); execvp(leftv[0],leftv); fprintf(stderr,"Invalid Command\n"); _exit(127);}
    pid_t p2=fork(); if(p2==0){ dup2(fds[0],0); close(fds[1]); close(fds[0]); execvp(rightv[0],rightv); fprintf(stderr,"Invalid Command\n"); _exit(127);}
    close(fds[0]); close(fds[1]);
    int w1, w2; waitpid(p1,&w1,0); waitpid(p2,&w2,0);
    if(WIFEXITED(w2)) return WEXITSTATUS(w2);
    return 1;
}

static void free_command(Command *c) {
    if (!c) return;
    free_argv(c->argv);
    free(c->in_redir);
    free(c->out_redir);
}
static void free_pipeline(Pipeline *p) {
    free_command(&p->left);
    if (p->has_pipe) free_command(&p->right);
}

static int exec_command(Command *cmd){
    if (!cmd || !cmd->argv || !cmd->argv[0]) return 0;
    if(cmd->is_builtin) return run_builtin(cmd);
    return spawn_with_redirects(cmd->argv, cmd->in_redir, cmd->out_redir, cmd->append);
}
static int exec_pipeline(Pipeline *p){
    if(!p->has_pipe) return exec_command(&p->left);
    if(p->left.is_builtin || p->right.is_builtin){ fprintf(stderr, "Invalid Command\n"); return 1; }
    return spawn_pipeline(p->left.argv, p->right.argv);
}

// Main evaluator
static int eval_line(const char *line){
    Token toks[MAX_TOKENS]; int ntok = tokenize(line, toks); if(ntok<=0) return 0;
    int idx=0; int last_status=0;
    while(idx < ntok){
        Pipeline pl; if(parse_pipeline(toks, ntok, &idx, &pl)!=0){ free_pipeline(&pl); free_tokens(toks, ntok); return 1; }
        ChainOp op = CHAIN_END;
        if(idx < ntok){ 
            TokType t = toks[idx].type; 
            if(t==T_SEMI) op=CHAIN_SEMI; 
            else if(t==T_AND) op=CHAIN_AND; 
            else if(t==T_OR) op=CHAIN_OR; 
            else op=CHAIN_END; 
            if(op!=CHAIN_END) idx++; 
        }
        int status = exec_pipeline(&pl);
        last_status = status;
        free_pipeline(&pl);
        if ((op == CHAIN_AND && status != 0) || (op == CHAIN_OR && status == 0)) {
            // Skip tokens until the next sequential command separator (;) or end of line
            while (idx < ntok && toks[idx].type != T_SEMI) {
                idx++;
            }
        }
    }
    free_tokens(toks, ntok);
    return last_status;
}

// Main
int main(void){
    signal(SIGINT, SIG_IGN);
    for(;;){
        char *line=NULL; size_t n=0;
        fprintf(stdout, "%s", PROMPT);
        fflush(stdout);

        ssize_t r = getline_tab(&line, &n, stdin);
        if(r < 0){ free(line); printf("\n"); break; }

        char *p=line; while(*p && isspace((unsigned char)*p)) p++;
        if(!*p){ free(line); continue; }

        history_add(line);
        (void)eval_line(line);
        free(line);
    }
    for(size_t i=0;i<history_len;i++) free(history_buf[i]);
    return 0;
}