/*
 * This code is part of QLLVM.
 *
 * (C) Copyright QCFlow 2026.
 *
 * This code is licensed under the Apache License, Version 2.0. You may
 * obtain a copy of this license in the LICENSE file in the root directory
 * of this source tree or at https://www.apache.org/licenses/LICENSE-2.0.
 *
 * Any modifications or derivative works of this code must retain this
 * copyright notice, and modified files need to carry a notice indicating
 * that they have been altered from the originals.
 */
#include "ConsolidateBlocks.hpp"
#include "gen_qasm.hpp"
#include "Quantum/QuantumOps.h"
#include "mlir/Dialect/LLVMIR/LLVMDialect.h"
#include "mlir/Dialect/StandardOps/IR/Ops.h"
#include "mlir/IR/Matchers.h"
#include "mlir/IR/PatternMatch.h"
#include "mlir/Pass/Pass.h"
#include "mlir/Pass/PassManager.h"
#include "mlir/Target/LLVMIR.h"
#include "mlir/Transforms/DialectConversion.h"
#include "mlir/Transforms/Passes.h"
#include <iostream>
#include <string>
#include <utility>
#include <cassert>
#include "utils/circuit.hpp"
#include "utils/op.hpp"
#include "utils/gate_matrix.hpp"
#include "utils/get_matrix.hpp"
#include "utils/kak.hpp"
#include "utils/synthesis_cache.hpp"
#include "utils/local_unitary.hpp"
#include "utils/mutation_tracking.hpp"
#include "utils/synthesis_diagnostics.hpp"
#include "llvm/ADT/DenseSet.h"
#include "CommutativeCancellationPass.hpp"
#include <Eigen/Dense>
#include <eigen3/unsupported/Eigen/KroneckerProduct>
#include <eigen3/unsupported/Eigen/MatrixFunctions>
#include <unordered_map>
#include <tr1/unordered_map>
#include <cmath>
#include <algorithm>
#include <cstdio>
#include <llvm/ADT/DenseMap.h>

namespace qllvm {
using namespace std::complex_literals;

namespace {
thread_local llvm::DenseMap<uint64_t, Eigen::MatrixXcd> gGateMatByLocation;

static int gateLocation(mlir::quantum::ValueSemanticsInstOp op) {
  return op.getOperation()
      ->getAttrOfType<mlir::IntegerAttr>(llvm::StringRef("location"))
      .getInt();
}

static Eigen::MatrixXcd gateMatCached(mlir::quantum::ValueSemanticsInstOp &op, int orient) {
  const int loc = gateLocation(op);
  const uint64_t key = (uint64_t(uint32_t(loc)) << 32) | uint32_t(orient & 1);
  if (auto it = gGateMatByLocation.find(key); it != gGateMatByLocation.end())
    return it->second;
  const Eigen::MatrixXcd mat = qllvm::matrix::getGateMat(op, orient);
  return gGateMatByLocation.insert({key, mat}).first->second;
}
} // namespace

void ConsolidateBlocks::getDependentDialects(DialectRegistry &registry) const {
  registry.insert<LLVM::LLVMDialect>();
}

static thread_local std::unordered_map<std::string, int> qbit_vect;
static thread_local std::unordered_map<int, std::vector<std::pair<std::string, int64_t>>> hashTableindex;
static thread_local std::unordered_set<std::string> basic_gateset;

// calculate the matrix of single-qubit or two-qubit quantum gate block
Eigen::MatrixXcd totalMat(std::vector<mlir::quantum::ValueSemanticsInstOp> &blocks){
  // Merge_u3_gate also calls this helper outside block collection.
  if (std::all_of(blocks.begin(), blocks.end(), [](auto op) { return op.getNumResults() == 1; })) {
    Eigen::Matrix2cd result = Eigen::Matrix2cd::Identity();
    for (auto op : blocks)
      result = matrix::getGateMat(op, 0) * result;
    return result;
  }
  int current_bit = 0;
  int total_bit = 0;
  bool Positive = true;

  static const Eigen::Matrix2cd id_op = Eigen::Matrix2cd::Identity();
  Eigen::MatrixXcd total_mat;
  Eigen::MatrixXcd current_mat;
  Eigen::MatrixXcd temp1;
  Eigen::MatrixXcd temp2;

  std::vector<std::pair<std::string, int64_t>> total_qbits_index;
  std::pair<std::string, int64_t> index_1qbits;
  bool first = true;

  for (auto it = blocks.rbegin(); it != blocks.rend(); ++it) {
    auto &op = *it;
    current_bit = op.getNumResults();
    auto number = op.getOperation()->getAttrOfType<mlir::IntegerAttr>(llvm::StringRef("location")).getInt();
    const auto &current_qbits_index = hashTableindex[number];
    if(current_bit > 1){
      Positive = qllvm::matrix::ForwardOrReverse(current_qbits_index,qbit_vect);
      if(Positive){
        current_mat = gateMatCached(op, 0);
      }else{
        current_mat = gateMatCached(op, 1);
      }
    }else{
      current_mat = gateMatCached(op, 0);
      index_1qbits = current_qbits_index.front();
    }

    if(first)
    {
      first = false;
      total_mat = current_mat;
      total_bit = current_bit;
      if(current_bit == 1){
        total_qbits_index.emplace_back(index_1qbits);
      }else{
        if(!Positive){
          total_qbits_index.emplace_back(current_qbits_index.back());
          total_qbits_index.emplace_back(current_qbits_index.front());
        }else{
          total_qbits_index = current_qbits_index;
        }
      }  
    }else{
      if(current_bit == total_bit){
        if(current_bit == 2){
          total_mat = total_mat * current_mat;
        }else if(current_bit == 1){
          total_qbits_index.emplace_back(index_1qbits);
          if(index_1qbits == total_qbits_index.front()){
            total_mat = total_mat * current_mat;
            total_qbits_index.pop_back();
          }else{
            auto if_positive = qllvm::matrix::ForwardOrReverse(total_qbits_index,qbit_vect);
            if(if_positive){
              temp1 = Eigen::kroneckerProduct(id_op,total_mat);
              temp2 = Eigen::kroneckerProduct(current_mat,id_op);
              total_mat = temp1 * temp2;
              total_bit = 2;
            }else{
              temp1 = Eigen::kroneckerProduct(total_mat,id_op);
              temp2 = Eigen::kroneckerProduct(id_op,current_mat);
              total_mat = temp1 * temp2;
              total_bit = 2;
              total_qbits_index.pop_back();
              total_qbits_index.insert(total_qbits_index.begin(),index_1qbits);
            }
          }
            
        }
      }else if(current_bit < total_bit){
        if(index_1qbits == total_qbits_index.front()){
          // temp1 = Eigen::kroneckerProduct(current_mat,id_op);
          temp1 = Eigen::kroneckerProduct(id_op,current_mat);
        }else{
          temp1 = Eigen::kroneckerProduct(current_mat,id_op);
          // temp1 = Eigen::kroneckerProduct(id_op,current_mat);
        }
        total_mat = total_mat * temp1;
      }else if(current_bit > total_bit){
        index_1qbits = total_qbits_index.front();
        total_qbits_index.clear();
        if(!Positive){
          total_qbits_index.emplace_back(current_qbits_index.back());
          total_qbits_index.emplace_back(current_qbits_index.front());
        }else{
          total_qbits_index = current_qbits_index;
        }

        if(total_qbits_index.front() == index_1qbits){
          // temp1 = Eigen::kroneckerProduct(total_mat,id_op);
          temp1 = Eigen::kroneckerProduct(id_op,total_mat);
        }else{
          // temp1 = Eigen::kroneckerProduct(id_op,total_mat);
          temp1 = Eigen::kroneckerProduct(total_mat,id_op);
        }
        total_bit = 2;
        total_mat = temp1 * current_mat;
      }
    }
  }
  return total_mat;
}

static bool isBoundary(mlir::quantum::ValueSemanticsInstOp op) {
  return op.name() == "mz" || op.name() == "reset" ||
         op->getParentOfType<mlir::quantum::CtrlURegion>();
}

//   find the single-qubit quantum gate block
void find_runs(std::vector<mlir::quantum::ValueSemanticsInstOp> &current_run,
                mlir::quantum::ValueSemanticsInstOp op,int owner_or_user){
  //current_run: the incomplete run sequence, op: the current gate, owner_or_user=0 find the previous gate, owner_or_user=1 find the next gate
  mlir::quantum::ValueSemanticsInstOp op_t;
  op_t = op;
  while(true){
    auto operand = op_t.getOperand(0);
    auto operation = operand.dyn_cast_or_null<mlir::OpResult>().getOwner();
    auto owner = dyn_cast_or_null<mlir::quantum::ValueSemanticsInstOp>(operation);
    //user
    auto return_value = *op_t.result().begin();
    if(owner_or_user == 0){
      if(owner){
        if(owner.getNumResults() == 1){
          if(isBoundary(owner) || !operand.hasOneUse() || owner->getBlock() != op_t->getBlock()){
            return;
          }
          // label the onebit, represent that the single-qubit gate has been found, ensure that there is no duplicate single-qubit gate sequence
          int onebit = owner.getOperation()->getAttrOfType<mlir::IntegerAttr>(llvm::StringRef("onebit")).getInt();
          if(onebit == 0){
            current_run.insert(current_run.begin(), owner);
            mlir::OpBuilder rewriter(owner);
            owner.getOperation()->setAttr(llvm::StringRef("onebit"),mlir::IntegerAttr::get(rewriter.getI32Type(), 1));
            op_t = owner;
          }else{
            return;
          }
        }else{
          return;
        }
      }else{
        return;
      }
    }else{
      if (return_value.hasOneUse()) {
        // get that one user
        auto user = *return_value.user_begin();
        // cast to a inst op
        if (auto next_inst = dyn_cast_or_null<mlir::quantum::ValueSemanticsInstOp>(user)) {
          if(next_inst.getNumResults() == 1 && !isBoundary(next_inst) && next_inst->getBlock() == op_t->getBlock()){
            int onebit = next_inst.getOperation()->getAttrOfType<mlir::IntegerAttr>(llvm::StringRef("onebit")).getInt();
            if(onebit == 0){
              current_run.emplace_back(next_inst);
            mlir::OpBuilder rewriter(next_inst);
              next_inst.getOperation()->setAttr(llvm::StringRef("onebit"),mlir::IntegerAttr::get(rewriter.getI32Type(), 1));
              op_t = next_inst;
            }else{
              return;
            }
          }else{
            return;
          }
        }else{
          return;
        }
      }else{
        return;
      }
    } 
  }
  
}

bool judge_same_index(std::vector<std::pair<std::string, int64_t>> index_block,std::vector<mlir::quantum::ValueSemanticsInstOp> &sideop,mlir::quantum::ValueSemanticsInstOp &op,int owner_user){
  /*
  index_block: the index of the block
  op: the current quantum gate
  sideop: the outermost quantum gate
  owner_user:  owner_user = 0 the leftmost, owner_user = 1 the rightmost
  */ 
  
  mlir::quantum::ValueSemanticsInstOp tmp_op;
  mlir::quantum::ValueSemanticsInstOp tmp_op2; 

  // to ensure that the gate does not appear in different blocks
  if(op.getOperation()->getAttrOfType<mlir::IntegerAttr>(llvm::StringRef("selected")).getInt()){
    return false;
  }
  // Single-qubit gates must act on a wire in this block (never accept all 1q ops).
  if (op.getNumResults() == 1) {
    if (index_block.empty())
      return false;
    auto number =
        op.getOperation()
            ->getAttrOfType<mlir::IntegerAttr>(llvm::StringRef("location"))
            .getInt();
    const auto &wire = hashTableindex[number].front();
    for (const auto &idx : index_block) {
      if (idx == wire)
        return true;
    }
    return false;
  }

  // the current is a two-qubit quantum gate
  if(op.getNumResults() == 2){
    // get the index of the current quantum gate
    auto number = op.getOperation()->getAttrOfType<mlir::IntegerAttr>(llvm::StringRef("location")).getInt();
    auto index = hashTableindex[number];
    // find the position of the original quantum gate index in the current quantum gate index
    auto it1 = std::find(index_block.begin(), index_block.end(), index.front());
    auto it2 = std::find(index_block.begin(), index_block.end(), index.back());
    
    // the index of the current quantum gate is the same as the index of the block
    if(it1 != index_block.end() && it2 != index_block.end()){
      tmp_op = sideop.front();
      tmp_op2 = sideop.back();
      std::vector<mlir::Value> oprands;
      auto it_1 = std::find(oprands.begin(), oprands.end(), op.getResult(0));
      auto it_2 = std::find(oprands.begin(), oprands.end(), op.getResult(0));

      if(owner_user == 0){
        // get the all Oprand parameters of the leftmost quantum gate of the block (input)
        oprands.emplace_back(tmp_op.getOperand(0));
        oprands.emplace_back(tmp_op2.getOperand(0));
        if(tmp_op.getNumResults() == 2){
          oprands.emplace_back(tmp_op.getOperand(1));
        }
        if(tmp_op2.getNumResults() == 2){
          oprands.emplace_back(tmp_op2.getOperand(1));
        }
        // check if the result parameters of the current quantum gate are in the Oprand parameters
        it_1 = std::find(oprands.begin(), oprands.end(), op.getResult(0));
        it_2 = std::find(oprands.begin(), oprands.end(), op.getResult(1));
      }else if(owner_user == 1){
        // get the all Result parameters of the leftmost quantum gate of the block (output)
        oprands.emplace_back(tmp_op.getResult(0));
        oprands.emplace_back(tmp_op2.getResult(0));
        if(tmp_op.getNumResults() == 2){
          oprands.emplace_back(tmp_op.getResult(1));
        }
        if(tmp_op2.getNumResults() == 2){
          oprands.emplace_back(tmp_op2.getResult(1));
        }
        // check if the Operand parameters of the current quantum gate are in the Result parameters
        it_1 = std::find(oprands.begin(), oprands.end(), op.getOperand(0));
        it_2 = std::find(oprands.begin(), oprands.end(), op.getOperand(1));
      }
      // op has the same index as the block
      if(it_1 != oprands.end() && it_2 != oprands.end()){
        return true;
      }
    }
  }
  return false;
}

void update_sizeop(std::vector<mlir::quantum::ValueSemanticsInstOp> &sideop,mlir::quantum::ValueSemanticsInstOp &op,int owner_user){
 
  mlir::quantum::ValueSemanticsInstOp tmp_op;
  mlir::quantum::ValueSemanticsInstOp tmp_op2;

  if(op.getNumResults() == 1){
    if(sideop.size() == 1){
      sideop.emplace_back(op);
    }else if(sideop.size() == 2){
      tmp_op = sideop.front();
      tmp_op2 = sideop.back();
      int find = 0;
      if(owner_user == 1){
        if(tmp_op.getNumResults() == 1){
          if(op.getOperand(0) == tmp_op.getResult(0)){
            *sideop.begin() = op;
            find = 1;
          }
        }else{
          if(op.getOperand(0) == tmp_op.getResult(0) || op.getOperand(0) == tmp_op.getResult(1)){
            *sideop.begin() = op;
            find = 1;
          }
        }

        if(tmp_op2.getNumResults() == 1){
          if(op.getOperand(0) == tmp_op2.getResult(0)){
            sideop.pop_back();
            sideop.emplace_back(op);
            find = 1;
          }
        }else{
          if(op.getOperand(0) == tmp_op2.getResult(0) || op.getOperand(0) == tmp_op2.getResult(1)){
            sideop.pop_back();
            sideop.emplace_back(op);
            find = 1;
          }
        }
      }else{
        if(tmp_op.getNumResults() == 1){
          if(op.getResult(0) == tmp_op.getOperand(0)){
            *sideop.begin() = op;
            find = 1;
          }
        }else{
          if(op.getResult(0) == tmp_op.getOperand(0) || op.getResult(0) == tmp_op.getOperand(1)){
            *sideop.begin() = op;
            find = 1;
          }
        }

        if(tmp_op2.getNumResults() == 1){
          if(op.getResult(0) == tmp_op2.getOperand(0)){
            sideop.pop_back();
            sideop.emplace_back(op);
            find = 1;
          }
        }else{
          if(op.getResult(0) == tmp_op2.getOperand(0) || op.getResult(0) == tmp_op2.getOperand(1)){
            sideop.pop_back();
            sideop.emplace_back(op);
            find = 1;
          }
        }
      }
      if(find == 0){
        if(tmp_op.getNumResults() == 2){
          *sideop.begin() = op;
        }
        if(tmp_op2.getNumResults() == 2){
          sideop.pop_back();
          sideop.emplace_back(op);
        }
      }
    }
  }else if(op.getNumResults() == 2){
    sideop.clear();
    sideop.emplace_back(op);
  }

}

void find_blocks(std::vector<mlir::quantum::ValueSemanticsInstOp> &current_block, 
mlir::quantum::ValueSemanticsInstOp &op,std::vector<std::pair<std::string, int64_t>> &total_index,std::vector<mlir::quantum::ValueSemanticsInstOp> &sideop,
                      int owner_or_user){
  std::vector<mlir::quantum::ValueSemanticsInstOp> list_owner;
  mlir::quantum::ValueSemanticsInstOp tmp_op1 = NULL;
  mlir::quantum::ValueSemanticsInstOp tmp_op2 = NULL;
  if(owner_or_user == 0){
    int num = op.getNumResults();
    std::vector<std::vector<mlir::quantum::ValueSemanticsInstOp>> all_owner;
    for(int i = 0;i < num;i++){
      auto operand = op.getOperand(i);
      auto operation = operand.dyn_cast_or_null<mlir::OpResult>().getOwner();
      auto owner = dyn_cast_or_null<mlir::quantum::ValueSemanticsInstOp>(operation);
      if(owner && !isBoundary(owner) && owner->getBlock() == op->getBlock()){
        if(owner.getNumResults() == 2){
          list_owner.clear();
          list_owner.emplace_back(owner);
          auto it = std::find(all_owner.begin(), all_owner.end(), list_owner);
          if(it == all_owner.end()){
            all_owner.emplace_back(list_owner);
          }
        }else{
          list_owner.clear();
          list_owner.emplace_back(owner);
          find_runs(list_owner,owner,0);
          all_owner.emplace_back(list_owner);
        }
      }
    }
    if(all_owner.size() == 0){
      return;
    }
    if(num == 2){
      auto number = op.getOperation()->getAttrOfType<mlir::IntegerAttr>(llvm::StringRef("location")).getInt();
      auto current_qbits_index = hashTableindex[number];

      bool Positive = qllvm::matrix::ForwardOrReverse(current_qbits_index,qbit_vect);
      if(!Positive){
        reverse(all_owner.begin(),all_owner.end());
      }
      if(all_owner.front().front().getNumResults() == 2 && all_owner.back().front().getNumResults() == 1){
        reverse(all_owner.begin(),all_owner.end());
      }
    }

    int i = 0;
    for(auto &owner_list: all_owner){
      auto owner = owner_list.front();
      if(judge_same_index(total_index,sideop,owner,0)){
        if(i == 0){
          tmp_op1 = owner;
          i++;
        }else{
          tmp_op2 = owner;
        }
        current_block.insert(current_block.begin(),owner_list.begin(),owner_list.end());
        for(auto &op1:owner_list){
          mlir::OpBuilder rewriter(op1);
          op1.getOperation()->setAttr(llvm::StringRef("selected"),mlir::IntegerAttr::get(rewriter.getI32Type(), 1));
        }

        update_sizeop(sideop,owner,0);
      }
    }
    
    if(tmp_op1 != NULL && tmp_op2 == NULL){
      find_blocks(current_block,tmp_op1,total_index,sideop,0);
    }else if(tmp_op1 != NULL && tmp_op2 != NULL && sideop.size() == 1){
      find_blocks(current_block,tmp_op2,total_index,sideop,0);
    }else if(tmp_op1 != NULL && tmp_op2 != NULL && sideop.size() == 2){
      auto operand = tmp_op1.getOperand(0);
      auto operation = operand.dyn_cast_or_null<mlir::OpResult>().getOwner();
      auto owner = dyn_cast_or_null<mlir::quantum::ValueSemanticsInstOp>(operation);
      auto operand2 = tmp_op2.getOperand(0);
      auto operation2 = operand2.dyn_cast_or_null<mlir::OpResult>().getOwner();
      auto owner2 = dyn_cast_or_null<mlir::quantum::ValueSemanticsInstOp>(operation2);
      if(owner != NULL && owner2 != NULL){
        if(judge_same_index(total_index,sideop,owner,0) && judge_same_index(total_index,sideop,owner2,0)){
          find_blocks(current_block,tmp_op1,total_index,sideop,0);
        }
      }
    }
    
  }else if(owner_or_user == 1){
    std::vector<std::vector<mlir::quantum::ValueSemanticsInstOp>> all_user;
    tmp_op1 = NULL;
    tmp_op2 = NULL;
    int num = op.getNumResults();
    for(int i = 0;i < num;i++){
      auto return_value = *op.result().begin();
      if(i == 1){
        return_value = op.getResults().back();
      }
      if(return_value.hasOneUse()){
        auto user = *return_value.user_begin();
        if (auto next_inst = dyn_cast_or_null<mlir::quantum::ValueSemanticsInstOp>(user)){
          if(isBoundary(next_inst) || next_inst->getBlock() != op->getBlock()) continue;
          if(next_inst.getNumResults() == 2){
            list_owner.clear();
            list_owner.emplace_back(next_inst);
            auto it = std::find(all_user.begin(), all_user.end(), list_owner);
            if(it == all_user.end()){
              all_user.emplace_back(list_owner);
            }
          }else{
            list_owner.clear();
            list_owner.emplace_back(next_inst);
            find_runs(list_owner,next_inst,1);
            all_user.emplace_back(list_owner);
          }
        }
      }
    }
    if(all_user.size() == 0){
      return;
    }

    if(num == 2){
      auto number = op.getOperation()->getAttrOfType<mlir::IntegerAttr>(llvm::StringRef("location")).getInt();
      auto current_qbits_index = hashTableindex[number];

      bool Positive = qllvm::matrix::ForwardOrReverse(current_qbits_index,qbit_vect);
      if(!Positive){
        reverse(all_user.begin(),all_user.end());
      }
      if(all_user.front().front().getNumResults() == 2 && all_user.back().front().getNumResults() == 1){
        reverse(all_user.begin(),all_user.end());
      }
    }

    int i = 0;
    for(auto &user_list: all_user){
      auto user = user_list.front();

      if(judge_same_index(total_index,sideop,user,1)){
      
        if(i == 0){
          tmp_op1 = user_list.back();
          i++;
        }else{
          tmp_op2 = user_list.back();
        }
        current_block.insert(current_block.end(),user_list.begin(),user_list.end());
        for(auto &op1:user_list){
          mlir::OpBuilder rewriter(op1);
          op1.getOperation()->setAttr(llvm::StringRef("selected"),mlir::IntegerAttr::get(rewriter.getI32Type(), 1));
        }
        user = user_list.back();
        update_sizeop(sideop,user,1);
      }
    }

    if(tmp_op1 != NULL && tmp_op2 == NULL){ 
      find_blocks(current_block,tmp_op1,total_index,sideop,1);
    }else if(tmp_op1 != NULL && tmp_op2 != NULL && sideop.size() == 1){
      find_blocks(current_block,tmp_op2,total_index,sideop,1);
    }else if(tmp_op1 != NULL && tmp_op2 != NULL && sideop.size() == 2){
      auto return_value = *tmp_op1.result().begin();
      auto return_value2 = *tmp_op2.result().begin();
      mlir::quantum::ValueSemanticsInstOp next_inst = NULL;
      mlir::quantum::ValueSemanticsInstOp next_inst2 = NULL;
      if(return_value.hasOneUse()) {
        auto user1 = *return_value.user_begin();
        next_inst = dyn_cast_or_null<mlir::quantum::ValueSemanticsInstOp>(user1);
      }
      if(return_value2.hasOneUse()){
        auto user2 = *return_value2.user_begin();
        next_inst2 = dyn_cast_or_null<mlir::quantum::ValueSemanticsInstOp>(user2);
      }

      if(next_inst != NULL && next_inst2 != NULL){
        if(judge_same_index(total_index,sideop,next_inst,1) && judge_same_index(total_index,sideop,next_inst2,1)){
          find_blocks(current_block,tmp_op1,total_index,sideop,1);
        }
      }
    }
  }
}

// Modified: embed every gate on its actual axes, including trailing gates on
// different wires. A 1q-only synthesis is still a 4x4 two-wire operator.
static Eigen::Matrix4cd totalMatFromKakTmp(const std::vector<kak::TMP_OP> &ops) {
  Eigen::Matrix4cd result = Eigen::Matrix4cd::Identity();
  for (const auto &op : ops) {
    std::vector<size_t> axes(op.indexs.begin(), op.indexs.end());
    auto local = matrix::getGateMat({op.name, op.params}, 0);
    result = matrix::embedLocalUnitary(local, axes, 2) * result;
  }
  return result;
}

void del_1q_sequence(std::vector<mlir::quantum::ValueSemanticsInstOp> &run,std::vector<mlir::quantum::ValueSemanticsInstOp> &deadOps){
   /*
  run: the collection of single-qubit quantum gate blocks
  deadOps: the collection of gates to be deleted
  */
  Eigen::Matrix2cd test_matrix;
  test_matrix = totalMat(run);
  // calculate the matrix form of the single-qubit quantum gate block
  std::vector<std::string> basis_names = {};

  if(basic_gateset.size() > 0){
    basis_names.clear();
    if(basic_gateset.find("rz") != basic_gateset.end() && basic_gateset.find("ry") != basic_gateset.end()){
        basis_names.emplace_back("ZYZ");
    }
    if(basic_gateset.find("rx") != basic_gateset.end() && basic_gateset.find("ry") != basic_gateset.end()){
        basis_names.emplace_back("XYX");
    }
    if(basic_gateset.find("rz") != basic_gateset.end() && basic_gateset.find("rx") != basic_gateset.end()){
        basis_names.emplace_back("ZXZ");
        basis_names.emplace_back("XZX");
    }
    if(basic_gateset.find("sx") != basic_gateset.end() && basic_gateset.find("x") != basic_gateset.end()){
        basis_names.emplace_back("ZSXX");
    }
    if(basic_gateset.find("rz") != basic_gateset.end() && basic_gateset.find("sx") != basic_gateset.end()){
        basis_names.emplace_back("ZSX");
    }
  }

  std::vector<qllvm::utils::EulerBasis> target_basis_set;
  for(int i = 0;i < basis_names.size();i++){
      auto basis = qllvm::utils::euler_Basis_FromStr(basis_names[i]);
      target_basis_set.emplace_back(basis);
  }
  auto *cache = synthesis::currentCache;
  std::vector<utils::qop_t> simplified_seq;
  std::string key;
  if (cache) key = synthesis::matrixKey(test_matrix, basic_gateset);
  if (!cache || !cache->matrices1q.find(key, simplified_seq)) {
    simplified_seq = utils::leastcost_basis(test_matrix, target_basis_set);
    if (cache) cache->matrices1q.insert(key, simplified_seq);
  }
  auto last = run.back();
  auto first = run.front();
    // create the quantum gate according to the generated sequence
  if(simplified_seq.size() < run.size()){
    if(simplified_seq.size() == 0){
      mlir::Value inputQubit = first->getOperand(0);
      last->getResult(0).replaceAllUsesWith(inputQubit);
      for (auto &op_to_delete : run) {
        deadOps.emplace_back(op_to_delete);
      }
      return;
    }

    auto op = last;
    std::vector<mlir::quantum::ValueSemanticsInstOp> new_ops;
    mlir::OpBuilder rewriter(op);
    rewriter.setInsertionPointAfter(last);

    for(auto &[pauli_inst, thetas]: simplified_seq){
      std::vector<mlir::Value> param_val;
      for(auto theta : thetas){
        mlir::Value theta_val = rewriter.create<mlir::ConstantOp>(
          op.getLoc(), mlir::FloatAttr::get(rewriter.getF64Type(), theta));
        param_val.emplace_back(theta_val);
      }

      std::vector<mlir::Type> ret_types{first.getOperand(0).getType()};
      if(param_val.size()!=0){
        auto new_inst = rewriter.create<mlir::quantum::ValueSemanticsInstOp>(
              op.getLoc(), llvm::makeArrayRef(ret_types), pauli_inst,
              llvm::makeArrayRef(new_ops.empty() ? first.getOperand(0) : new_ops.back().getResult(0)),
              llvm::makeArrayRef(param_val));
        new_ops.emplace_back(new_inst);
      }else{
        auto new_inst = rewriter.create<mlir::quantum::ValueSemanticsInstOp>(
            op.getLoc(), llvm::makeArrayRef(ret_types), pauli_inst,
            llvm::makeArrayRef(new_ops.empty() ? first.getOperand(0) : new_ops.back().getResult(0)),
            llvm::None);
        new_ops.emplace_back(new_inst);
      }
    }
    auto last_inst_orig = run.back();
    if (new_ops.empty()) {
      auto first_inst_orig = run.front();
      (*last_inst_orig.result_begin())
          .replaceAllUsesWith(first_inst_orig.getOperand(0));
    } else {
      auto last_inst_new = new_ops.back();
      (*last_inst_orig.result_begin())
          .replaceAllUsesWith(*last_inst_new.result_begin());
    }
    for (auto &op_to_delete : run) {
      deadOps.emplace_back(op_to_delete);
    }
  }
}

// Use the same wire order for the original matrix, KAK and the replacement.
// Track both SSA chains even if the result is empty or only touches one wire.
static void kak_decompose_u3(std::vector<mlir::quantum::ValueSemanticsInstOp> &block,
                             std::vector<mlir::quantum::ValueSemanticsInstOp> &deadOps) {
  if (block.size() < 2) return;
  auto pair = std::find_if(block.begin(), block.end(), [](auto op) {
    return op.getNumResults() == 2;
  });
  if (pair == block.end()) return;
  auto wires = hashTableindex.at(gateLocation(*pair));
  if (wires.size() != 2 || wires[0] == wires[1]) return;
  if (!matrix::ForwardOrReverse(wires, qbit_vect)) std::swap(wires[0], wires[1]);
  llvm::DenseSet<mlir::Operation *> members;
  for (auto op : block) {
    if (isBoundary(op) || op->getBlock() != pair->getOperation()->getBlock() ||
        op->getAttrOfType<mlir::IntegerAttr>("selected").getInt() ||
        !members.insert(op.getOperation()).second) return;
  }
  std::sort(block.begin(), block.end(), [](auto a, auto b) {
    return gateLocation(a) < gateLocation(b);
  });
  mlir::Value inputs[2], outputs[2];
  size_t oldTwo = 0;
  for (auto op : block) {
    const auto &indices = hashTableindex.at(gateLocation(op));
    oldTwo += indices.size() == 2;
    for (size_t j = 0; j < indices.size(); ++j) {
      const unsigned axis = indices[j] == wires[0] ? 0 : 1;
      if (indices[j] != wires[axis]) return;
      auto operand = op.getOperand(j);
      if (!inputs[axis]) {
        if (members.count(operand.getDefiningOp())) return;
        inputs[axis] = operand;
      } else if (outputs[axis] != operand || !operand.hasOneUse()) {
        return;
      }
      outputs[axis] = op.getResult(j);
    }
  }
  auto anchor = block.back();
  for (auto output : outputs) {
    if (!output) return;
    for (auto *user : output.getUsers())
      if (user->getBlock() != anchor->getBlock() || !anchor->isBeforeInBlock(user)) return;
  }

  const Eigen::Matrix4cd original = totalMat(block);
  // An empty vector also signals failed synthesis. Only an exact scalar
  // identity can bypass both wires without any synthesized gates.
  const bool identity = std::abs(std::abs(original(0, 0)) - 1.0) <= 1e-12 &&
      original == original(0, 0) * Eigen::Matrix4cd::Identity();
  std::vector<kak::TMP_OP> gates;
  if (!identity) {
    gates = kak::KAK().expand(original, {0, 1}, basic_gateset);
    if (gates.empty()) return;
  }
  const size_t newTwo = std::count_if(gates.begin(), gates.end(),
      [](const auto &g) { return g.indexs.size() == 2; });
  // Removing an entangler can require additional local basis changes.
  const bool cheaper = newTwo < oldTwo ||
      (newTwo == oldTwo && gates.size() < block.size());
  if (synthesis::allowDiagnostic())
    std::cerr << "kak block=" << block.size() << " tmp=" << gates.size()
              << " old2=" << oldTwo << " new2=" << newTwo << "\n";
  if (!cheaper || !matrix::sameLocalUnitary(original, totalMatFromKakTmp(gates))) return;

  mlir::OpBuilder builder(anchor);
  builder.setInsertionPointAfter(anchor);
  for (const auto &gate : gates) {
    std::vector<mlir::Value> args, params;
    std::vector<mlir::Type> types;
    for (int axis : gate.indexs) {
      args.push_back(inputs[axis]);
      types.push_back(inputs[axis].getType());
    }
    for (double angle : gate.params)
      params.push_back(builder.create<mlir::ConstantOp>(
          anchor.getLoc(), builder.getF64FloatAttr(angle)));
    auto replacement = builder.create<mlir::quantum::ValueSemanticsInstOp>(
        anchor.getLoc(), llvm::makeArrayRef(types), gate.name,
        llvm::makeArrayRef(args), llvm::makeArrayRef(params));
    for (size_t j = 0; j < gate.indexs.size(); ++j)
      inputs[gate.indexs[j]] = replacement.getResult(j);
  }
  for (int i = 0; i < 2; ++i)
    outputs[i].replaceAllUsesWith(inputs[i]);
  for (auto op : block) {
    op->setAttr("selected", builder.getI32IntegerAttr(1));
    deadOps.push_back(op);
  }
}

void ConsolidateBlocks::runOnOperation() {
  // Modified: CompilationPipeline owns the cache across optimization rounds.
  gGateMatByLocation.clear();
  int counts =0;

  basic_gateset = basic_gate;
  qbit_vect.clear();
  hashTableindex.clear();

  mlir::IntegerType i32 = mlir::IntegerType::get(&getContext(), 32);
  mlir::IntegerAttr attrSelected0 = mlir::IntegerAttr::get(i32, 0);
  mlir::IntegerAttr attrSelected1 = mlir::IntegerAttr::get(i32, 1);
  mlir::IntegerAttr attrOnebit0 = mlir::IntegerAttr::get(i32, 0);
  mlir::IntegerAttr attrOnebit1 = mlir::IntegerAttr::get(i32, 1);
  getOperation().walk([&](mlir::quantum::QallocOp op) {
    qbit_vect.emplace(op.name().str(),counts++);
  });
  
  int loc = 0;
  getOperation().walk([&](mlir::quantum::ValueSemanticsInstOp op) {
    op.getOperation()->setAttr(llvm::StringRef("selected"), attrSelected0);
    op.getOperation()->setAttr(llvm::StringRef("onebit"), attrOnebit0);
    op.getOperation()->setAttr(llvm::StringRef("location"), mlir::IntegerAttr::get(i32, loc++));
  });
  qllvm::OP::fillQubitIndexTable(getOperation(), hashTableindex);

  std::vector<std::vector<mlir::quantum::ValueSemanticsInstOp>> blocks;
  std::vector<std::vector<mlir::quantum::ValueSemanticsInstOp>> runs;
  std::vector<mlir::quantum::ValueSemanticsInstOp> deadOps;
  std::vector<mlir::quantum::ValueSemanticsInstOp> current_block;
  std::vector<mlir::quantum::ValueSemanticsInstOp> current_run;
  std::vector<std::pair<std::string, int64_t>> total_index;

  if(printCountAndDepth||syn){
    circuit::getGateCountAndTopOp(before_gate_count, top_op, getOperation());
    int depth = 0;
    if (*c_d==0){
      for (auto &op : top_op) {
        depth = circuit::getDepth(op);
        before_circuit_depth = depth > before_circuit_depth ? depth : before_circuit_depth;
      }
    }else{
      before_circuit_depth = *c_d;
    }
  }

  getOperation().walk([&](mlir::quantum::ValueSemanticsInstOp op) {
    int onebit = op.getOperation()->getAttrOfType<mlir::IntegerAttr>(llvm::StringRef("onebit")).getInt();
    if(op.getNumResults() == 1 && onebit == 0 && !isBoundary(op)){
      op.getOperation()->setAttr(llvm::StringRef("onebit"), attrOnebit1);
      current_run.clear();
      current_run.emplace_back(op);
      find_runs(current_run,op,0);
      find_runs(current_run,op,1);
      runs.emplace_back(current_run);
    } 
  });

  getOperation().walk([&](mlir::quantum::ValueSemanticsInstOp op) {
    op.getOperation()->setAttr(llvm::StringRef("onebit"), attrOnebit0);
  });

  getOperation().walk([&](mlir::quantum::ValueSemanticsInstOp op) {
    int selected = op.getOperation()->getAttrOfType<mlir::IntegerAttr>(llvm::StringRef("selected")).getInt();
    if(op.getNumResults() == 2 && selected == 0 && !isBoundary(op)){
      op.getOperation()->setAttr(llvm::StringRef("selected"), attrSelected1);
      std::vector<mlir::quantum::ValueSemanticsInstOp> sideop;
      current_block.clear();
      current_block.emplace_back(op);
      sideop.emplace_back(op);
      total_index = hashTableindex.at(gateLocation(op));
      find_blocks(current_block,op,total_index,sideop,0);
      sideop.clear();
      sideop.emplace_back(op);
      find_blocks(current_block,op,total_index,sideop,1);
      blocks.emplace_back(current_block);
    }  
  });


  getOperation().walk([&](mlir::quantum::ValueSemanticsInstOp op) {
    op.getOperation()->setAttr(llvm::StringRef("selected"), attrSelected0);
  });

  deadOps.clear();
  for (auto &elem : blocks) {
    kak_decompose_u3(elem, deadOps);
  }
  int selected = 0;
  int stop = 0;
  for(auto &run: runs){
    stop = 0;
    selected = 0;
    if(run.size() <= 1){
      continue;
    }
    for(auto &op: run){
       selected = op.getOperation()->getAttrOfType<mlir::IntegerAttr>(llvm::StringRef("selected")).getInt();
       if(selected){
        stop = 1;
        break;
       }
    }
    if(stop == 0){
      del_1q_sequence(run,deadOps);
    }
  }
  if (!deadOps.empty()) optimization::markChanged();
  for(auto &op : deadOps){
    op->dropAllUses();
    op.erase();
  }
  getOperation().walk([](mlir::quantum::ValueSemanticsInstOp op) {
    op->removeAttr("location");
    op->removeAttr("selected");
    op->removeAttr("onebit");
  });

  if(printCountAndDepth||syn){
    circuit::getGateCountAndTopOp(after_gate_count, top_op, getOperation());
    int depth = 0;
    for (auto &op : top_op) {
      depth = circuit::getDepth(op);
      after_circuit_depth = depth > after_circuit_depth ? depth : after_circuit_depth;
      *c_d = after_circuit_depth;
    }
    if(printCountAndDepth){
      *p += (before_gate_count-after_gate_count);
      *q += (before_circuit_depth-after_circuit_depth);
    }
    if(syn){
      if(before_gate_count-after_gate_count == 0 && before_circuit_depth-after_circuit_depth == 0){
        *o += 1;
        if(*o == 5)
          *e = 0;
          else
          *e = 1;
      }else{
        *o = 0;
      }
    }
  }
}
}
// namespace qllvm
