#ifndef exception__LexException_h
#define exception__LexException_h
#include <iostream>
#include <exception>
#include <string>

class LexerException : public std::exception {
private:
    std::string message;

public:
    // 构造函数
    LexerException(int index, int row, int col, std::string source, std::string filePath, std::string message){
        // 展示报错的源码
        std::string buff;
        std::string errBuff;

        // 向前读取三行
        int i = index-1;
        int len = 0;
        for (; i>=0; i--){
            if(len==0 and !(source[i] == '\n' || source[i] == '\r')){
                errBuff += ' ';
            }
            if(source[i] == '\n' || source[i] == '\r')
                len++;
            if(len == 3)
                break;
        }
        for (i++; i< source.length(); i++){
            if(i>index and (source[i] == '\n' || source[i] == '\r')){
                break;
            }
            buff += source[i];
        }
        printf("\033[1m%s \033[0m\033[1;31m[%d:%d]\033[0m\n", filePath.c_str(), row, col);
        printf("%s\n", buff.c_str());
        printf("\033[1;31m%s^~~~~ %s\033[0m\n", errBuff.c_str(), message.c_str());
    }

    // 重写 what() 方法
    virtual const char* what() const noexcept override {
        return "";
    }
};


#endif // 结束条件编译：exception__LexException_h。
